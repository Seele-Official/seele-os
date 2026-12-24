// Modern VirtIO block device driver (VirtIO 1.2 §5.2).
//
// Exposes `dev::BlockDevice` (schedulable, synchronous, block-aligned I/O) and
// `trap::ExternalHandler` (completion IRQ handler). Buffers are translated
// page-by-page via `vm::k::translate()` outside `m_lock` into zero-copy
// scatter-gather chains; requests larger than one chain are transparently
// chunked. Up to `MAX_INFLIGHT` requests execute concurrently on one split
// virtqueue, and waiters block uninterruptibly so in-flight DMA buffers stay
// valid until completion.

#include "drivers/virtio/blk.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <span>
#include <string.h>

#include "arch/riscv.h"
#include "arch/trap.h"
#include "concurrency/lock_guard.h"
#include "concurrency/spinlock.h"
#include "concurrency/wait_queue.h"
#include "dev/block_device.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "drivers/registry.h"
#include "drivers/virtio/mmio.h"
#include "drivers/virtio/virtqueue.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "platform/device.h"
#include "sched/schedule.h"
#include "sched/sleep_mode.h"
#include "uapi/syscall.h"
#include "util/interface.h"
#include "util/result.h"

namespace drivers::virtio::blk {
namespace {

// VirtIO block feature bits (VirtIO 1.2 §5.2.3).
constexpr uint64_t F_SIZE_MAX = uint64_t{1} << 1;
constexpr uint64_t F_SEG_MAX = uint64_t{1} << 2;
constexpr uint64_t F_RO = uint64_t{1} << 5;
constexpr uint64_t F_BLK_SIZE = uint64_t{1} << 6;
constexpr uint64_t F_FLUSH = uint64_t{1} << 9;

constexpr uint64_t SUPPORTED_FEATURES = F_SIZE_MAX | F_SEG_MAX | F_RO | F_BLK_SIZE | F_FLUSH;

// VirtIO block config space offsets relative to MMIO CONFIG_BASE (§5.2.4).
constexpr uint64_t CFG_CAPACITY = 0x00;
constexpr uint64_t CFG_SIZE_MAX = 0x08;
constexpr uint64_t CFG_SEG_MAX = 0x0c;
constexpr uint64_t CFG_BLK_SIZE = 0x14;
constexpr uint64_t CFG_MIN_SIZE = 0x08;

// VirtIO block request types (§5.2.6).
constexpr uint32_t REQ_T_IN = 0;
constexpr uint32_t REQ_T_OUT = 1;
constexpr uint32_t REQ_T_FLUSH = 4;

// VirtIO block status bytes (§5.2.6).
constexpr uint8_t STATUS_OK = 0;
constexpr uint8_t STATUS_PENDING = 0xff;

constexpr uint32_t VIRTIO_SECTOR_SIZE = 512;
constexpr uint32_t IRQ_PRIORITY = 1;

constexpr uint16_t DEFAULT_QUEUE_SIZE = 128;
constexpr std::size_t MAX_INFLIGHT = 16;
constexpr std::size_t MAX_DATA_SEGS = 16;
constexpr std::size_t MAX_CHAIN_SEGS = MAX_DATA_SEGS + 2;

struct blk_req_header {
    uint32_t type = 0;
    uint32_t reserved = 0;
    uint64_t sector = 0;
};

static_assert(sizeof(blk_req_header) == 16);
static_assert(offsetof(blk_req_header, sector) == 8);

struct alignas(64) slot_dma {
    blk_req_header header{};
    uint8_t status = STATUS_PENDING;
};

static_assert(sizeof(slot_dma) == 64);
static_assert(MAX_INFLIGHT * sizeof(slot_dma) <= riscv::PGSIZE,
              "per-slot DMA request headers/status bytes must fit in one 4 KiB page");

[[nodiscard]] constexpr bool is_power_of_two(uint32_t value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
}

[[nodiscard]] constexpr uint16_t floor_power_of_two(uint32_t value) noexcept {
    uint16_t result = 1;
    while(static_cast<uint32_t>(result) * 2 <= value) {
        result = static_cast<uint16_t>(result * 2);
    }
    return result;
}

class VirtioBlk final : public Implements<dev::BlockDevice, trap::ExternalHandler> {
public:
    VirtioBlk(MmioTransport transport,
              dev::block_info info,
              uint32_t sectors_per_block,
              uint32_t max_data_segs,
              uint32_t max_seg_bytes,
              uint16_t queue_size,
              phymem::UniquePage vq_page,
              phymem::UniquePage dma_page) noexcept :
        m_transport(transport), m_info(info), m_sectors_per_block(sectors_per_block),
        m_max_data_segs(max_data_segs), m_max_seg_bytes(max_seg_bytes),
        m_vq_page(std::move(vq_page)), m_dma_page(std::move(dma_page)),
        m_dma_phys(to_uint64(m_dma_page.get())),
        m_dma(to_pointer<slot_dma>(vm::k::p2v(m_dma_page.get()))) {
        memset(m_dma, 0, riscv::PGSIZE);
        m_vq.init(queue_size,
                  to_pointer<void>(vm::k::p2v(m_vq_page.get())),
                  to_uint64(m_vq_page.get()));
        for(int8_t& slot: m_desc_to_slot) {
            slot = -1;
        }
    }

    VirtioBlk(const VirtioBlk&) = delete;
    VirtioBlk& operator= (const VirtioBlk&) = delete;

    [[nodiscard]] bool init_queue() noexcept {
        return m_transport.setup_queue(0, m_vq);
    }

    void mark_driver_ok() noexcept {
        m_transport.add_status(STATUS_DRIVER_OK);
    }

    void fail_device() noexcept {
        m_transport.fail();
    }

    [[nodiscard]] const dev::block_info& info() const noexcept override {
        return m_info;
    }

    void handle(uint32_t) noexcept override {
        LockGuard guard{m_lock};
        const uint32_t isr = m_transport.ack_interrupt();
        if(isr == 0) {
            return;
        }

        bool reclaimed = false;
        while(const auto used = m_vq.pop_used()) {
            const int8_t slot_idx = m_desc_to_slot[used->head];
            SEELE_ASSERT(slot_idx >= 0 && static_cast<std::size_t>(slot_idx) < MAX_INFLIGHT,
                         "virtio-blk: completion for unknown descriptor head");
            m_desc_to_slot[used->head] = -1;

            slot_state& slot = m_slots[slot_idx];
            slot.status = *static_cast<volatile const uint8_t*>(&m_dma[slot_idx].status);
            slot.completed = true;
            (void)slot.waiter.wake_one();
            reclaimed = true;
        }

        if(reclaimed) {
            m_slot_waiters.wake_all();
        }
    }

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t lba,
                                              std::span<std::byte> out) noexcept override {
        return transfer(lba, vaddr(out.data()), out.size(), true);
    }

    [[nodiscard]] Result<void> do_write_blocks(uint64_t lba,
                                               std::span<const std::byte> data) noexcept override {
        return transfer(lba, vaddr(data.data()), data.size(), false);
    }

    [[nodiscard]] Result<void> do_flush() noexcept override {
        sched::might_sleep();
        return submit_request(REQ_T_FLUSH, 0, {});
    }

private:
    struct slot_state {
        bool in_use = false;
        bool completed = false;
        uint8_t status = STATUS_PENDING;
        WaitQueue waiter{};
    };

    [[nodiscard]] std::size_t gather_segments(Vaddr base_va,
                                              std::size_t remaining,
                                              bool is_read,
                                              buffer_seg* out_segs,
                                              std::size_t& out_count) const noexcept {
        const uint64_t required_perm = is_read ? (riscv::PTE_R | riscv::PTE_W) : riscv::PTE_R;
        const std::size_t block_size = m_info.block_size;

        std::size_t seg_count = 0;
        std::size_t gathered = 0;
        while(gathered < remaining) {
            const Vaddr cur_va = base_va + gathered;
            const std::size_t page_off = to_uint64(cur_va) & riscv::PGOFFSET_MASK;
            std::size_t step = std::min(remaining - gathered, riscv::PGSIZE - page_off);
            step = std::min(step, static_cast<std::size_t>(m_max_seg_bytes));

            const auto pa = vm::k::translate(cur_va, required_perm);
            SEELE_ASSERT(pa.has_value(),
                         "virtio-blk: DMA buffer {:#x} is not mapped with required permissions",
                         cur_va);
            const uint64_t phys = to_uint64(*pa);

            if(seg_count > 0 &&
               out_segs[seg_count - 1].addr + out_segs[seg_count - 1].len == phys &&
               out_segs[seg_count - 1].len <= m_max_seg_bytes - static_cast<uint32_t>(step)) {
                out_segs[seg_count - 1].len += static_cast<uint32_t>(step);
            } else {
                if(seg_count == m_max_data_segs) {
                    break;
                }
                out_segs[seg_count++] = buffer_seg{
                    .addr = phys,
                    .len = static_cast<uint32_t>(step),
                    .device_writable = is_read,
                };
            }
            gathered += step;
        }

        // Round down to a whole multiple of logical block_size so every VirtIO
        // request starts and ends on a block boundary.
        const std::size_t chunk_bytes = gathered - (gathered % block_size);
        SEELE_ASSERT(chunk_bytes >= block_size,
                     "virtio-blk: gathered scatter-gather chunk is smaller than one block");

        std::size_t excess = gathered - chunk_bytes;
        while(excess > 0) {
            SEELE_ASSERT(seg_count > 0, "virtio-blk: segment trim underflow");
            buffer_seg& tail = out_segs[seg_count - 1];
            if(tail.len <= excess) {
                excess -= tail.len;
                --seg_count;
            } else {
                tail.len -= static_cast<uint32_t>(excess);
                excess = 0;
            }
        }

        out_count = seg_count;
        return chunk_bytes;
    }

    [[nodiscard]] Result<void>
        transfer(uint64_t lba, Vaddr base_va, std::size_t byte_len, bool is_read) noexcept {
        sched::might_sleep();

        const uint32_t req_type = is_read ? REQ_T_IN : REQ_T_OUT;
        const std::size_t block_size = m_info.block_size;

        buffer_seg data_segs[MAX_DATA_SEGS]{};
        uint64_t cur_lba = lba;
        std::size_t done = 0;

        while(done < byte_len) {
            // Translate outside m_lock so g_kernel_pt_lock never nests with m_lock.
            std::size_t seg_count = 0;
            const std::size_t chunk_bytes =
                gather_segments(base_va + done, byte_len - done, is_read, data_segs, seg_count);
            const uint64_t sector = cur_lba * m_sectors_per_block;
            SEELE_TRY_VOID(submit_request(req_type,
                                          sector,
                                          std::span<const buffer_seg>{data_segs, seg_count}));

            done += chunk_bytes;
            cur_lba += chunk_bytes / block_size;
        }
        return {};
    }

    [[nodiscard]] std::size_t find_free_slot_locked() const noexcept {
        for(std::size_t i = 0; i < MAX_INFLIGHT; ++i) {
            if(!m_slots[i].in_use) {
                return i;
            }
        }
        return MAX_INFLIGHT;
    }

    [[nodiscard]] Result<void> submit_request(uint32_t type,
                                              uint64_t sector,
                                              std::span<const buffer_seg> data_segs) noexcept {
        const std::size_t needed_descs = data_segs.size() + 2;
        buffer_seg chain[MAX_CHAIN_SEGS]{};

        std::size_t slot_idx = MAX_INFLIGHT;
        while(slot_idx == MAX_INFLIGHT) {
            const auto wait_status = m_slot_waiters.wait(
                m_lock,
                sched::SleepMode::Uninterruptible,
                [&]() noexcept {
                    if(m_vq.free_count() < needed_descs) {
                        return true;
                    }
                    const std::size_t candidate = find_free_slot_locked();
                    if(candidate == MAX_INFLIGHT) {
                        return true;
                    }

                    slot_idx = candidate;
                    slot_state& slot = m_slots[slot_idx];
                    slot.in_use = true;
                    slot.completed = false;
                    slot.status = STATUS_PENDING;

                    slot_dma& dma = m_dma[slot_idx];
                    dma.header = blk_req_header{.type = type, .reserved = 0, .sector = sector};
                    dma.status = STATUS_PENDING;

                    const uint64_t slot_phys = m_dma_phys + slot_idx * sizeof(slot_dma);
                    std::size_t seg_i = 0;
                    chain[seg_i++] = buffer_seg{
                        .addr = slot_phys + offsetof(slot_dma, header),
                        .len = sizeof(blk_req_header),
                        .device_writable = false,
                    };
                    for(const buffer_seg& seg: data_segs) {
                        chain[seg_i++] = seg;
                    }
                    chain[seg_i++] = buffer_seg{
                        .addr = slot_phys + offsetof(slot_dma, status),
                        .len = sizeof(uint8_t),
                        .device_writable = true,
                    };

                    const auto head = m_vq.push(std::span<const buffer_seg>{chain, seg_i});
                    SEELE_ASSERT(head.has_value(),
                                 "virtio-blk: push failed despite checked descriptor count");
                    m_desc_to_slot[*head] = static_cast<int8_t>(slot_idx);
                    m_transport.notify(0);
                    return false;
                },
                [](bool) noexcept {});
            SEELE_ASSERT(wait_status != WaitQueue::WaitStatus::PreInterrupted,
                         "virtio-blk: uninterruptible slot wait interrupted");
        }

        slot_state& slot = m_slots[slot_idx];
        bool done = false;
        uint8_t status = STATUS_PENDING;
        while(!done) {
            const auto wait_status = slot.waiter.wait(
                m_lock,
                sched::SleepMode::Uninterruptible,
                [&]() noexcept {
                    if(!slot.completed) {
                        return true;
                    }
                    status = slot.status;
                    slot.in_use = false;
                    done = true;
                    m_slot_waiters.wake_all();
                    return false;
                },
                [&](bool) noexcept {
                    if(slot.completed) {
                        status = slot.status;
                        slot.in_use = false;
                        done = true;
                        m_slot_waiters.wake_all();
                    }
                });
            SEELE_ASSERT(wait_status != WaitQueue::WaitStatus::PreInterrupted,
                         "virtio-blk: uninterruptible DMA wait interrupted");
        }

        if(status != STATUS_OK) {
            return std::unexpected(uapi::err::IO);
        }
        return {};
    }

    MmioTransport m_transport{};
    dev::block_info m_info{};
    uint32_t m_sectors_per_block = 1;
    uint32_t m_max_data_segs = MAX_DATA_SEGS;
    uint32_t m_max_seg_bytes = UINT32_MAX;
    phymem::UniquePage m_vq_page{};
    phymem::UniquePage m_dma_page{};
    uint64_t m_dma_phys = 0;
    slot_dma* m_dma = nullptr;
    SplitVirtqueue m_vq{};

    // Lock order: VirtioBlk::m_lock -> scheduler lock. Never call vm::k::translate()
    // or LOG_* while holding m_lock.
    Spinlock m_lock{};
    WaitQueue m_slot_waiters{};
    slot_state m_slots[MAX_INFLIGHT]{};
    int8_t m_desc_to_slot[SplitVirtqueue::MAX_QUEUE_SIZE]{};
};

}  // namespace

drivers::probe_result probe(platform::Device& device, MmioTransport transport) noexcept {
    if(transport.config_size() < CFG_MIN_SIZE) {
        return drivers::probe_result::failed();
    }

    transport.reset();
    transport.add_status(STATUS_ACKNOWLEDGE);
    transport.add_status(STATUS_DRIVER);

    const auto features = transport.negotiate_features(SUPPORTED_FEATURES);
    if(!features.has_value()) {
        LOG_WARN("virtio-blk: {} feature negotiation failed", device.name());
        transport.fail();
        return drivers::probe_result::failed();
    }

    const uint64_t capacity_sectors = transport.read_config_u64(CFG_CAPACITY);
    if(capacity_sectors == 0) {
        LOG_WARN("virtio-blk: {} reported zero capacity", device.name());
        transport.fail();
        return drivers::probe_result::failed();
    }

    uint32_t block_size = VIRTIO_SECTOR_SIZE;
    if((*features & F_BLK_SIZE) != 0 && transport.config_size() >= CFG_BLK_SIZE + 4) {
        const uint32_t advertised = transport.read_config_u32(CFG_BLK_SIZE);
        if(advertised != 0) {
            if(advertised < VIRTIO_SECTOR_SIZE || advertised > riscv::PGSIZE ||
               !is_power_of_two(advertised)) {
                LOG_WARN("virtio-blk: {} unsupported blk_size {}", device.name(), advertised);
                transport.fail();
                return drivers::probe_result::failed();
            }
            block_size = advertised;
        }
    }

    const uint32_t sectors_per_block = block_size / VIRTIO_SECTOR_SIZE;
    const uint64_t block_count = capacity_sectors / sectors_per_block;
    if(block_count == 0) {
        LOG_WARN("virtio-blk: {} capacity smaller than one logical block", device.name());
        transport.fail();
        return drivers::probe_result::failed();
    }

    const uint32_t queue_max = transport.queue_max_size(0);
    if(queue_max < 4) {
        LOG_WARN("virtio-blk: {} queue_max {} too small", device.name(), queue_max);
        transport.fail();
        return drivers::probe_result::failed();
    }
    const uint16_t queue_size =
        floor_power_of_two(std::min<uint32_t>(DEFAULT_QUEUE_SIZE, queue_max));

    uint32_t max_data_segs = std::min<uint32_t>(MAX_DATA_SEGS, queue_size - 2);
    if((*features & F_SEG_MAX) != 0 && transport.config_size() >= CFG_SEG_MAX + 4) {
        const uint32_t seg_max = transport.read_config_u32(CFG_SEG_MAX);
        if(seg_max != 0) {
            max_data_segs = std::min(max_data_segs, seg_max);
        }
    }
    if(max_data_segs < 2) {
        LOG_WARN("virtio-blk: {} max_data_segs {} too small for page-crossing blocks",
                 device.name(),
                 max_data_segs);
        transport.fail();
        return drivers::probe_result::failed();
    }

    uint32_t max_seg_bytes = UINT32_MAX;
    if((*features & F_SIZE_MAX) != 0 && transport.config_size() >= CFG_SIZE_MAX + 4) {
        const uint32_t size_max = transport.read_config_u32(CFG_SIZE_MAX);
        if(size_max != 0) {
            if(size_max < block_size) {
                LOG_WARN("virtio-blk: {} size_max {} smaller than block_size {}",
                         device.name(),
                         size_max,
                         block_size);
                transport.fail();
                return drivers::probe_result::failed();
            }
            max_seg_bytes = size_max;
        }
    }

    phymem::UniquePage vq_page = phymem::alloc();
    phymem::UniquePage dma_page = phymem::alloc();
    if(!vq_page || !dma_page) {
        LOG_WARN("virtio-blk: {} out of physical pages for DMA rings", device.name());
        transport.fail();
        return drivers::probe_result::failed();
    }

    void* const storage = drivers::alloc_private<VirtioBlk>();
    if(storage == nullptr) {
        LOG_WARN("virtio-blk: private arena exhausted for {}", device.name());
        transport.fail();
        return drivers::probe_result::failed();
    }

    const dev::block_info info{
        .block_size = block_size,
        .block_count = block_count,
        .read_only = (*features & F_RO) != 0,
        .supports_flush = (*features & F_FLUSH) != 0,
    };

    auto* self = ::new (storage) VirtioBlk{transport,
                                           info,
                                           sectors_per_block,
                                           max_data_segs,
                                           max_seg_bytes,
                                           queue_size,
                                           std::move(vq_page),
                                           std::move(dma_page)};

    if(!self->init_queue()) {
        LOG_WARN("virtio-blk: {} failed to configure virtqueue 0", device.name());
        self->fail_device();
        self->~VirtioBlk();
        return drivers::probe_result::failed();
    }

    const auto line = device.irq();
    if(!line.has_value() || !trap::register_external_handler(line->number, *self, IRQ_PRIORITY)) {
        LOG_WARN("virtio-blk: {} requires a usable interrupt line", device.name());
        self->fail_device();
        self->~VirtioBlk();
        return drivers::probe_result::failed();
    }

    self->mark_driver_ok();
    LOG_DEBUG("virtio-blk: {} irq {} qsize {} segs {} blk_size {}",
              device.name(),
              line->number,
              queue_size,
              max_data_segs,
              block_size);
    return drivers::probe_result::bound(self);
}

}  // namespace drivers::virtio::blk
