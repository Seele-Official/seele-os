#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "drivers/virtio/virtqueue.h"
#include <gtest/gtest.h>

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

struct MockDevice {
    uint16_t queue_size = 0;
    virtq_desc* desc = nullptr;
    virtq_avail_header* avail = nullptr;
    uint16_t* avail_ring = nullptr;
    virtq_used_header* used = nullptr;
    virtq_used_elem* used_ring = nullptr;
    uint16_t next_avail = 0;
    uint16_t next_used = 0;

    MockDevice(uint16_t size, void* memory) {
        queue_size = size;
        const ring_layout layout = SplitVirtqueue::compute_layout(size);
        auto* base = static_cast<std::byte*>(memory);
        desc = reinterpret_cast<virtq_desc*>(base + layout.desc_offset);
        avail = reinterpret_cast<virtq_avail_header*>(base + layout.avail_offset);
        avail_ring =
            reinterpret_cast<uint16_t*>(base + layout.avail_offset + sizeof(virtq_avail_header));
        used = reinterpret_cast<virtq_used_header*>(base + layout.used_offset);
        used_ring = reinterpret_cast<virtq_used_elem*>(base + layout.used_offset +
                                                       sizeof(virtq_used_header));
    }

    std::optional<uint16_t> pop_avail() {
        if(avail->idx == next_avail) {
            return std::nullopt;
        }
        const uint16_t head = avail_ring[next_avail & (queue_size - 1)];
        ++next_avail;
        return head;
    }

    void push_used(uint16_t head, uint32_t len) {
        virtq_used_elem& elem = used_ring[next_used & (queue_size - 1)];
        elem.id = head;
        elem.len = len;
        ++next_used;
        used->idx = next_used;
    }
};

TEST(VirtqueueTest, LayoutFitsInOnePage) {
    const ring_layout layout = SplitVirtqueue::compute_layout(SplitVirtqueue::MAX_QUEUE_SIZE);
    EXPECT_EQ(layout.desc_offset % 16, 0u);
    EXPECT_EQ(layout.avail_offset % 2, 0u);
    EXPECT_EQ(layout.used_offset % 4, 0u);
    EXPECT_LE(layout.total_bytes, 4096u);
}

TEST(VirtqueueTest, PushChainAndReclaim) {
    alignas(16) std::array<std::byte, 4096> mem{};
    constexpr uint16_t QSIZE = 8;
    constexpr uint64_t PHYS_BASE = 0x8000'0000ull;

    SplitVirtqueue vq;
    vq.init(QSIZE, mem.data(), PHYS_BASE);
    MockDevice dev{QSIZE, mem.data()};

    const ring_layout layout = SplitVirtqueue::compute_layout(QSIZE);
    EXPECT_EQ(vq.size(), QSIZE);
    EXPECT_EQ(vq.free_count(), QSIZE);
    EXPECT_EQ(vq.desc_phys(), PHYS_BASE + layout.desc_offset);
    EXPECT_EQ(vq.avail_phys(), PHYS_BASE + layout.avail_offset);
    EXPECT_EQ(vq.used_phys(), PHYS_BASE + layout.used_offset);

    const std::array<buffer_seg, 3> segs{
        {
         {.addr = 0x1000, .len = 16, .device_writable = false},
         {.addr = 0x2000, .len = 512, .device_writable = true},
         {.addr = 0x3000, .len = 1, .device_writable = true},
         }
    };

    const auto head = vq.push(segs);
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(vq.free_count(), QSIZE - 3);
    EXPECT_EQ(dev.avail->idx, 1u);

    const auto dev_head = dev.pop_avail();
    ASSERT_TRUE(dev_head.has_value());
    EXPECT_EQ(*dev_head, *head);

    const virtq_desc& d0 = dev.desc[*dev_head];
    EXPECT_EQ(d0.addr, 0x1000u);
    EXPECT_EQ(d0.len, 16u);
    EXPECT_EQ(d0.flags, DESC_F_NEXT);

    const virtq_desc& d1 = dev.desc[d0.next];
    EXPECT_EQ(d1.addr, 0x2000u);
    EXPECT_EQ(d1.len, 512u);
    EXPECT_EQ(d1.flags, DESC_F_NEXT | DESC_F_WRITE);

    const virtq_desc& d2 = dev.desc[d1.next];
    EXPECT_EQ(d2.addr, 0x3000u);
    EXPECT_EQ(d2.len, 1u);
    EXPECT_EQ(d2.flags, DESC_F_WRITE);

    EXPECT_FALSE(vq.pop_used().has_value());

    dev.push_used(*dev_head, 513);
    const auto completed = vq.pop_used();
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(completed->head, *head);
    EXPECT_EQ(completed->len, 513u);
    EXPECT_EQ(vq.free_count(), QSIZE);
    EXPECT_FALSE(vq.pop_used().has_value());
}

TEST(VirtqueueTest, RejectsEmptyAndOverflowAllOrNothing) {
    alignas(16) std::array<std::byte, 4096> mem{};
    constexpr uint16_t QSIZE = 4;

    SplitVirtqueue vq;
    vq.init(QSIZE, mem.data(), 0x8000'1000ull);

    EXPECT_FALSE(vq.push({}).has_value());
    EXPECT_EQ(vq.free_count(), QSIZE);

    const std::array<buffer_seg, 3> three{
        {
         {.addr = 0x1000, .len = 16, .device_writable = false},
         {.addr = 0x2000, .len = 512, .device_writable = false},
         {.addr = 0x3000, .len = 1, .device_writable = true},
         }
    };
    ASSERT_TRUE(vq.push(three).has_value());
    EXPECT_EQ(vq.free_count(), 1u);

    const std::array<buffer_seg, 2> two{
        {
         {.addr = 0x4000, .len = 16, .device_writable = false},
         {.addr = 0x5000, .len = 1, .device_writable = true},
         }
    };
    EXPECT_FALSE(vq.push(two).has_value());
    EXPECT_EQ(vq.free_count(), 1u);
}

TEST(VirtqueueTest, ReclaimsUsingDriverPrivateLinkage) {
    alignas(16) std::array<std::byte, 4096> mem{};
    constexpr uint16_t QSIZE = 4;

    SplitVirtqueue vq;
    vq.init(QSIZE, mem.data(), 0x8000'2000ull);
    MockDevice dev{QSIZE, mem.data()};

    const std::array<buffer_seg, 3> segs{
        {
         {.addr = 0x1000, .len = 16, .device_writable = false},
         {.addr = 0x2000, .len = 64, .device_writable = true},
         {.addr = 0x3000, .len = 1, .device_writable = true},
         }
    };
    const auto head = vq.push(segs);
    ASSERT_TRUE(head.has_value());

    // Corrupt device-visible descriptor links to verify driver ignores them.
    dev.desc[*head].flags = 0;
    dev.desc[*head].next = 999;

    dev.push_used(*head, 65);
    const auto completed = vq.pop_used();
    ASSERT_TRUE(completed.has_value());
    EXPECT_EQ(vq.free_count(), QSIZE);
}

TEST(VirtqueueTest, IndexWrapAroundAcrossUint16Max) {
    alignas(16) std::array<std::byte, 4096> mem{};
    constexpr uint16_t QSIZE = 4;

    SplitVirtqueue vq;
    vq.init(QSIZE, mem.data(), 0x8000'3000ull);
    MockDevice dev{QSIZE, mem.data()};

    const std::array<buffer_seg, 1> seg{
        {
         {.addr = 0x1000, .len = 64, .device_writable = false},
         }
    };

    for(uint32_t i = 0; i < 65544u; ++i) {
        const auto head = vq.push(seg);
        ASSERT_TRUE(head.has_value());
        const auto dev_head = dev.pop_avail();
        ASSERT_TRUE(dev_head.has_value());
        EXPECT_EQ(*dev_head, *head);
        dev.push_used(*dev_head, 64);
        const auto used = vq.pop_used();
        ASSERT_TRUE(used.has_value());
        EXPECT_EQ(used->head, *head);
        EXPECT_EQ(used->len, 64u);
    }

    EXPECT_EQ(dev.avail->idx, static_cast<uint16_t>(65544u));
    EXPECT_EQ(dev.used->idx, static_cast<uint16_t>(65544u));
    EXPECT_EQ(vq.free_count(), QSIZE);
}

}  // namespace
