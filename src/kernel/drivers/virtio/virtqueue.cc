#include "drivers/virtio/virtqueue.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string.h>

#include "util/assert.h"

namespace drivers::virtio {

void SplitVirtqueue::init(uint16_t queue_size, void* memory, uint64_t phys_base) noexcept {
    SEELE_ASSERT(queue_size >= 4 && queue_size <= MAX_QUEUE_SIZE &&
                     (queue_size & (queue_size - 1)) == 0,
                 "virtqueue: queue_size must be a power of two in [4, 128]");
    SEELE_ASSERT(memory != nullptr, "virtqueue: null backing memory");
    SEELE_ASSERT((reinterpret_cast<uintptr_t>(memory) & 0xfu) == 0,
                 "virtqueue: backing memory must be 16-byte aligned");
    SEELE_ASSERT((phys_base & 0xfu) == 0, "virtqueue: phys_base must be 16-byte aligned");

    const ring_layout layout = compute_layout(queue_size);
    memset(memory, 0, layout.total_bytes);

    auto* const base = static_cast<std::byte*>(memory);
    m_desc = reinterpret_cast<virtq_desc*>(base + layout.desc_offset);
    m_avail = reinterpret_cast<virtq_avail_header*>(base + layout.avail_offset);
    m_avail_ring =
        reinterpret_cast<uint16_t*>(base + layout.avail_offset + sizeof(virtq_avail_header));
    m_used = reinterpret_cast<virtq_used_header*>(base + layout.used_offset);
    m_used_ring =
        reinterpret_cast<virtq_used_elem*>(base + layout.used_offset + sizeof(virtq_used_header));

    m_desc_phys = phys_base + layout.desc_offset;
    m_avail_phys = phys_base + layout.avail_offset;
    m_used_phys = phys_base + layout.used_offset;

    m_size = queue_size;
    m_mask = static_cast<uint16_t>(queue_size - 1);
    m_free_head = 0;
    m_free_count = queue_size;
    m_avail_idx = 0;
    m_last_used_idx = 0;

    for(uint16_t i = 0; i < queue_size; ++i) {
        m_chain_next[i] = (i + 1 < queue_size) ? static_cast<uint16_t>(i + 1) : INVALID_DESC;
        m_in_use[i] = false;
    }
    for(uint16_t i = queue_size; i < MAX_QUEUE_SIZE; ++i) {
        m_chain_next[i] = INVALID_DESC;
        m_in_use[i] = false;
    }
}

std::optional<uint16_t> SplitVirtqueue::push(std::span<const buffer_seg> segs) noexcept {
    SEELE_ASSERT(m_desc != nullptr, "virtqueue: push() before init()");
    if(segs.empty() || segs.size() > m_free_count) {
        return std::nullopt;
    }

    uint16_t head = INVALID_DESC;
    uint16_t prev = INVALID_DESC;

    for(std::size_t i = 0; i < segs.size(); ++i) {
        const uint16_t idx = m_free_head;
        SEELE_ASSERT(idx < m_size && !m_in_use[idx], "virtqueue: corrupted freelist");

        m_free_head = m_chain_next[idx];
        --m_free_count;
        m_in_use[idx] = true;
        m_chain_next[idx] = INVALID_DESC;

        virtq_desc& desc = m_desc[idx];
        desc.addr = segs[i].addr;
        desc.len = segs[i].len;
        desc.flags = segs[i].device_writable ? DESC_F_WRITE : 0;
        desc.next = 0;

        if(prev == INVALID_DESC) {
            head = idx;
        } else {
            m_desc[prev].flags |= DESC_F_NEXT;
            m_desc[prev].next = idx;
            m_chain_next[prev] = idx;
        }
        prev = idx;
    }

    m_avail_ring[m_avail_idx & m_mask] = head;
    // Publish all descriptor fields and the avail ring slot before advancing avail->idx.
    std::atomic_thread_fence(std::memory_order_release);

    ++m_avail_idx;
    *static_cast<volatile uint16_t*>(&m_avail->idx) = m_avail_idx;
    return head;
}

std::optional<used_entry> SplitVirtqueue::pop_used() noexcept {
    SEELE_ASSERT(m_desc != nullptr, "virtqueue: pop_used() before init()");

    const uint16_t device_idx = *static_cast<volatile const uint16_t*>(&m_used->idx);
    if(device_idx == m_last_used_idx) {
        return std::nullopt;
    }

    // Order the read of used->idx ahead of reading the completed element and DMA buffers.
    std::atomic_thread_fence(std::memory_order_acquire);

    const virtq_used_elem& elem = m_used_ring[m_last_used_idx & m_mask];
    const uint32_t raw_id = *static_cast<volatile const uint32_t*>(&elem.id);
    const uint32_t written_len = *static_cast<volatile const uint32_t*>(&elem.len);
    ++m_last_used_idx;

    SEELE_ASSERT(raw_id < m_size, "virtqueue: device returned out-of-range descriptor id");
    const uint16_t head = static_cast<uint16_t>(raw_id);
    SEELE_ASSERT(m_in_use[head], "virtqueue: device returned descriptor that is not in use");

    uint16_t cur = head;
    uint16_t reclaimed = 0;
    while(cur != INVALID_DESC) {
        SEELE_ASSERT(cur < m_size && m_in_use[cur] && reclaimed < m_size,
                     "virtqueue: invalid descriptor chain during reclaim");
        const uint16_t next = m_chain_next[cur];
        m_in_use[cur] = false;
        m_chain_next[cur] = m_free_head;
        m_free_head = cur;
        ++m_free_count;
        ++reclaimed;
        cur = next;
    }

    return used_entry{.head = head, .len = written_len};
}

}  // namespace drivers::virtio
