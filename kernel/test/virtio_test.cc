#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string.h>

#include "drivers/virtio/virtqueue.h"
#include "test/ktest.h"

namespace {

using drivers::virtio::DESC_F_NEXT;
using drivers::virtio::DESC_F_WRITE;
using drivers::virtio::SplitVirtqueue;
using drivers::virtio::buffer_seg;
using drivers::virtio::ring_layout;
using drivers::virtio::virtq_avail_header;
using drivers::virtio::virtq_desc;
using drivers::virtio::virtq_used_elem;
using drivers::virtio::virtq_used_header;

// Keep virtqueue ring memory in .bss rather than on the 16 KiB kernel stack.
alignas(16) std::byte g_vq_mem[4096];

struct MockDevice {
    uint16_t queue_size = 0;
    virtq_desc* desc = nullptr;
    virtq_avail_header* avail = nullptr;
    uint16_t* avail_ring = nullptr;
    virtq_used_header* used = nullptr;
    virtq_used_elem* used_ring = nullptr;
    uint16_t next_avail = 0;
    uint16_t next_used = 0;

    MockDevice(uint16_t size, void* memory) noexcept {
        this->queue_size = size;
        const ring_layout layout = SplitVirtqueue::compute_layout(size);
        auto* base = static_cast<std::byte*>(memory);
        this->desc = reinterpret_cast<virtq_desc*>(base + layout.desc_offset);
        this->avail = reinterpret_cast<virtq_avail_header*>(base + layout.avail_offset);
        this->avail_ring =
            reinterpret_cast<uint16_t*>(base + layout.avail_offset + sizeof(virtq_avail_header));
        this->used = reinterpret_cast<virtq_used_header*>(base + layout.used_offset);
        this->used_ring = reinterpret_cast<virtq_used_elem*>(base + layout.used_offset +
                                                             sizeof(virtq_used_header));
    }

    std::optional<uint16_t> pop_avail() noexcept {
        if(this->avail->idx == this->next_avail) {
            return std::nullopt;
        }
        const uint16_t head = this->avail_ring[this->next_avail & (this->queue_size - 1)];
        ++this->next_avail;
        return head;
    }

    void push_used(uint16_t head, uint32_t len) noexcept {
        virtq_used_elem& elem = this->used_ring[this->next_used & (this->queue_size - 1)];
        elem.id = head;
        elem.len = len;
        ++this->next_used;
        this->used->idx = this->next_used;
    }
};

struct[[= ktest::suite{"virtio"}]] VirtioSuite {
    void set_up() noexcept {
        memset(g_vq_mem, 0, sizeof(g_vq_mem));
    }

    [[= ktest::test]] void layout_fits_in_one_page() {
        const ring_layout layout = SplitVirtqueue::compute_layout(SplitVirtqueue::MAX_QUEUE_SIZE);
        KTEST_EXPECT_EQ(layout.desc_offset % 16, 0);
        KTEST_EXPECT_EQ(layout.avail_offset % 2, 0);
        KTEST_EXPECT_EQ(layout.used_offset % 4, 0);
        KTEST_EXPECT_LE(layout.total_bytes, 4096u);
    }

    [[= ktest::test]] void push_chain_and_reclaim() {
        constexpr uint16_t QSIZE = 8;
        constexpr uint64_t PHYS_BASE = 0x8000'0000ull;

        SplitVirtqueue vq;
        vq.init(QSIZE, g_vq_mem, PHYS_BASE);
        MockDevice dev{QSIZE, g_vq_mem};

        const ring_layout layout = SplitVirtqueue::compute_layout(QSIZE);
        KTEST_EXPECT_EQ(vq.size(), QSIZE);
        KTEST_EXPECT_EQ(vq.free_count(), QSIZE);
        KTEST_EXPECT_EQ(vq.desc_phys(), PHYS_BASE + layout.desc_offset);
        KTEST_EXPECT_EQ(vq.avail_phys(), PHYS_BASE + layout.avail_offset);
        KTEST_EXPECT_EQ(vq.used_phys(), PHYS_BASE + layout.used_offset);

        const buffer_seg segs[] = {
            {.addr = 0x1000, .len = 16,  .device_writable = false},
            {.addr = 0x2000, .len = 512, .device_writable = true },
            {.addr = 0x3000, .len = 1,   .device_writable = true },
        };

        const auto head = vq.push(std::span<const buffer_seg>{segs});
        KTEST_ASSERT_OK(head);
        KTEST_EXPECT_EQ(vq.free_count(), QSIZE - 3);
        KTEST_EXPECT_EQ(dev.avail->idx, 1);

        const auto dev_head = dev.pop_avail();
        KTEST_ASSERT_OK(dev_head);
        KTEST_EXPECT_EQ(*dev_head, *head);

        const virtq_desc& d0 = dev.desc[*dev_head];
        KTEST_EXPECT_EQ(d0.addr, 0x1000);
        KTEST_EXPECT_EQ(d0.len, 16);
        KTEST_EXPECT_EQ(d0.flags, DESC_F_NEXT);

        const virtq_desc& d1 = dev.desc[d0.next];
        KTEST_EXPECT_EQ(d1.addr, 0x2000);
        KTEST_EXPECT_EQ(d1.len, 512);
        KTEST_EXPECT_EQ(d1.flags, DESC_F_NEXT | DESC_F_WRITE);

        const virtq_desc& d2 = dev.desc[d1.next];
        KTEST_EXPECT_EQ(d2.addr, 0x3000);
        KTEST_EXPECT_EQ(d2.len, 1);
        KTEST_EXPECT_EQ(d2.flags, DESC_F_WRITE);

        KTEST_EXPECT(!vq.pop_used().has_value());

        dev.push_used(*dev_head, 513);
        const auto completed = vq.pop_used();
        KTEST_ASSERT_OK(completed);
        KTEST_EXPECT_EQ(completed->head, *head);
        KTEST_EXPECT_EQ(completed->len, 513);
        KTEST_EXPECT_EQ(vq.free_count(), QSIZE);
        KTEST_EXPECT(!vq.pop_used().has_value());
    }

    [[= ktest::test]] void rejects_empty_and_overflow_all_or_nothing() {
        constexpr uint16_t QSIZE = 4;

        SplitVirtqueue vq;
        vq.init(QSIZE, g_vq_mem, 0x8000'1000ull);

        KTEST_EXPECT(!vq.push({}).has_value());
        KTEST_EXPECT_EQ(vq.free_count(), QSIZE);

        const buffer_seg three[] = {
            {.addr = 0x1000, .len = 16,  .device_writable = false},
            {.addr = 0x2000, .len = 512, .device_writable = false},
            {.addr = 0x3000, .len = 1,   .device_writable = true },
        };
        KTEST_ASSERT_OK(vq.push(std::span<const buffer_seg>{three}));
        KTEST_EXPECT_EQ(vq.free_count(), 1);

        const buffer_seg two[] = {
            {.addr = 0x4000, .len = 16, .device_writable = false},
            {.addr = 0x5000, .len = 1,  .device_writable = true },
        };
        KTEST_EXPECT(!vq.push(std::span<const buffer_seg>{two}).has_value());
        KTEST_EXPECT_EQ(vq.free_count(), 1);
    }

    [[= ktest::test]] void reclaims_using_driver_private_linkage() {
        constexpr uint16_t QSIZE = 4;

        SplitVirtqueue vq;
        vq.init(QSIZE, g_vq_mem, 0x8000'2000ull);
        MockDevice dev{QSIZE, g_vq_mem};

        const buffer_seg segs[] = {
            {.addr = 0x1000, .len = 16, .device_writable = false},
            {.addr = 0x2000, .len = 64, .device_writable = true },
            {.addr = 0x3000, .len = 1,  .device_writable = true },
        };
        const auto head = vq.push(std::span<const buffer_seg>{segs});
        KTEST_ASSERT_OK(head);

        // Corrupt device-visible descriptor links to verify driver ignores them.
        dev.desc[*head].flags = 0;
        dev.desc[*head].next = 999;

        dev.push_used(*head, 65);
        const auto completed = vq.pop_used();
        KTEST_ASSERT_OK(completed);
        KTEST_EXPECT_EQ(vq.free_count(), QSIZE);
    }

    [[= ktest::test]] void index_wrap_around_across_uint16_max() {
        constexpr uint16_t QSIZE = 4;

        SplitVirtqueue vq;
        vq.init(QSIZE, g_vq_mem, 0x8000'3000ull);
        MockDevice dev{QSIZE, g_vq_mem};

        const buffer_seg seg[] = {
            {.addr = 0x1000, .len = 64, .device_writable = false},
        };

        for(uint32_t i = 0; i < 65544u; ++i) {
            const auto head = vq.push(std::span<const buffer_seg>{seg});
            KTEST_ASSERT_OK(head, "iter={}", i);
            const auto dev_head = dev.pop_avail();
            KTEST_ASSERT_OK(dev_head, "iter={}", i);
            KTEST_EXPECT_EQ(*dev_head, *head, "iter={}", i);
            dev.push_used(*dev_head, 64);
            const auto used = vq.pop_used();
            KTEST_ASSERT_OK(used, "iter={}", i);
            KTEST_EXPECT_EQ(used->head, *head, "iter={}", i);
            KTEST_EXPECT_EQ(used->len, 64, "iter={}", i);
        }

        KTEST_EXPECT_EQ(dev.avail->idx, static_cast<uint16_t>(65544u));
        KTEST_EXPECT_EQ(dev.used->idx, static_cast<uint16_t>(65544u));
        KTEST_EXPECT_EQ(vq.free_count(), QSIZE);
    }
};

KTEST_SUITE(VirtioSuite);

}  // namespace
