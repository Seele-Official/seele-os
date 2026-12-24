#pragma once

// VirtIO 1.2 Split Virtqueue ring layout and descriptor-chain state machine.
//
// Depends only on freestanding standard headers and `util/assert.h` so it can
// be exercised directly in the host test suite under ASan/UBSan. Caller owns
// both the backing DMA memory (one contiguous aligned buffer) and external
// locking.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace drivers::virtio {

inline constexpr uint16_t DESC_F_NEXT = 1u << 0;
inline constexpr uint16_t DESC_F_WRITE = 1u << 1;

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

static_assert(sizeof(virtq_desc) == 16);
static_assert(alignof(virtq_desc) == 8);
static_assert(offsetof(virtq_desc, addr) == 0);
static_assert(offsetof(virtq_desc, len) == 8);
static_assert(offsetof(virtq_desc, flags) == 12);
static_assert(offsetof(virtq_desc, next) == 14);

struct virtq_avail_header {
    uint16_t flags;
    uint16_t idx;
};

static_assert(sizeof(virtq_avail_header) == 4);

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
};

static_assert(sizeof(virtq_used_elem) == 8);

struct virtq_used_header {
    uint16_t flags;
    uint16_t idx;
};

static_assert(sizeof(virtq_used_header) == 4);

struct buffer_seg {
    uint64_t addr = 0;
    uint32_t len = 0;
    bool device_writable = false;
};

struct used_entry {
    uint16_t head = 0;
    uint32_t len = 0;
};

struct ring_layout {
    uint32_t desc_offset = 0;
    uint32_t avail_offset = 0;
    uint32_t used_offset = 0;
    uint32_t total_bytes = 0;
};

class SplitVirtqueue {
public:
    static constexpr uint16_t MAX_QUEUE_SIZE = 128;
    static constexpr uint16_t INVALID_DESC = 0xffffu;

    // Compute aligned byte offsets and total size for a split virtqueue of
    // `queue_size` entries (desc aligned 16, avail aligned 2, used aligned 4).
    [[nodiscard]] static constexpr ring_layout compute_layout(uint16_t queue_size) noexcept {
        const uint32_t n = static_cast<uint32_t>(queue_size);
        const uint32_t desc_offset = 0;
        const uint32_t desc_bytes = n * sizeof(virtq_desc);
        const uint32_t avail_offset = desc_offset + desc_bytes;
        const uint32_t avail_bytes = sizeof(virtq_avail_header) + n * sizeof(uint16_t) +
                                     sizeof(uint16_t);  // trailing used_event
        const uint32_t used_offset = (avail_offset + avail_bytes + 3u) & ~3u;
        const uint32_t used_bytes = sizeof(virtq_used_header) + n * sizeof(virtq_used_elem) +
                                    sizeof(uint16_t);  // trailing avail_event
        return ring_layout{
            .desc_offset = desc_offset,
            .avail_offset = avail_offset,
            .used_offset = used_offset,
            .total_bytes = used_offset + used_bytes,
        };
    }

    constexpr SplitVirtqueue() noexcept = default;

    SplitVirtqueue(const SplitVirtqueue&) = delete;
    SplitVirtqueue& operator= (const SplitVirtqueue&) = delete;

    // Bind backing DMA memory (at least `compute_layout(queue_size).total_bytes`,
    // 16-byte aligned) and zero-initialize all three rings.
    // Precondition: `queue_size` is a power of two in [4, MAX_QUEUE_SIZE].
    void init(uint16_t queue_size, void* memory, uint64_t phys_base) noexcept;

    [[nodiscard]] uint16_t size() const noexcept {
        return m_size;
    }

    [[nodiscard]] uint16_t free_count() const noexcept {
        return m_free_count;
    }

    [[nodiscard]] uint64_t desc_phys() const noexcept {
        return m_desc_phys;
    }

    [[nodiscard]] uint64_t avail_phys() const noexcept {
        return m_avail_phys;
    }

    [[nodiscard]] uint64_t used_phys() const noexcept {
        return m_used_phys;
    }

    // Allocate a descriptor chain for `segs`, publish its head into the avail
    // ring with a release barrier, and return the head descriptor index.
    // Returns std::nullopt (leaving queue state unchanged) if `segs` is empty
    // or exceeds `free_count()`.
    [[nodiscard]] std::optional<uint16_t> push(std::span<const buffer_seg> segs) noexcept;

    // Consume the next completed entry from the used ring (acquire barrier),
    // reclaim its descriptor chain using driver-private linkage, and return
    // `{head, len}`. Returns std::nullopt when no new completion is available.
    [[nodiscard]] std::optional<used_entry> pop_used() noexcept;

private:
    virtq_desc* m_desc = nullptr;
    virtq_avail_header* m_avail = nullptr;
    uint16_t* m_avail_ring = nullptr;
    virtq_used_header* m_used = nullptr;
    virtq_used_elem* m_used_ring = nullptr;

    uint64_t m_desc_phys = 0;
    uint64_t m_avail_phys = 0;
    uint64_t m_used_phys = 0;

    uint16_t m_size = 0;
    uint16_t m_mask = 0;
    uint16_t m_free_head = INVALID_DESC;
    uint16_t m_free_count = 0;
    uint16_t m_avail_idx = 0;
    uint16_t m_last_used_idx = 0;

    // Driver-owned chain linkage and ownership tracking so corrupted device
    // writes to descriptor memory cannot break freelist reclamation.
    uint16_t m_chain_next[MAX_QUEUE_SIZE]{};
    bool m_in_use[MAX_QUEUE_SIZE]{};
};

static_assert(SplitVirtqueue::compute_layout(SplitVirtqueue::MAX_QUEUE_SIZE).total_bytes <= 4096,
              "default 128-entry split virtqueue must fit in one 4 KiB page");

}  // namespace drivers::virtio
