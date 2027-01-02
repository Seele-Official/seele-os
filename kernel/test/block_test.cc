#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <string.h>

#include "arch/hart.h"
#include "dev/block_registry.h"
#include "io/block_device.h"
#include "mm/heap.h"
#include "platform/device.h"
#include "platform/platform.h"
#include "test/ktest.h"
#include "uapi/syscall.h"

namespace {

constexpr const char* DISK_MARKER = "HELLO-FROM-VIRTIO-DISK\n";
constexpr std::size_t LARGE_BUF_SIZE = 72 * 1024;  // > MAX_DATA_SEGS (16) * 4 KiB
constexpr std::size_t LARGE_BUF_OFFSET = 128;

// Static test buffers for > 64 KiB chunking tests (compiled only under SEELE_TESTS)
// so kernel stacks stay small.
alignas(4096) std::byte g_large_src[LARGE_BUF_SIZE + LARGE_BUF_OFFSET];
alignas(4096) std::byte g_large_dst[LARGE_BUF_SIZE + LARGE_BUF_OFFSET];

void fill_pattern(std::span<std::byte> buf, uint64_t seed) noexcept {
    for(std::size_t i = 0; i < buf.size(); ++i) {
        buf[i] = static_cast<std::byte>((seed * 131u + i * 17u + (i >> 8)) & 0xffu);
    }
}

io::BlockDevice* scratch_block_device() noexcept {
    io::BlockDevice* const blk1 = dev::find_block("blk1");
    return blk1 != nullptr ? blk1 : dev::find_block("blk0");
}

KTEST_CASE(block, probe_and_disk_marker) {
    KTEST_ASSERT(!dev::block_devices().empty());
    io::BlockDevice* const blk = scratch_block_device();
    KTEST_ASSERT(blk != nullptr);
    if(blk == dev::find_block("blk1")) {
        KTEST_EXPECT_EQ(blk, dev::block_device(1));
    } else {
        KTEST_EXPECT_EQ(blk, dev::block_device(0));
    }
    KTEST_EXPECT(blk->block_size() >= 512u);
    KTEST_EXPECT_EQ(blk->total_bytes(), uint64_t{1024 * 1024});
    KTEST_EXPECT(!blk->is_read_only());

    bool found_virtio_bound = false;
    bool found_virtio_absent = false;
    for(const platform::Device& item: platform::info().devices()) {
        KTEST_EXPECT_NE(item.status(), platform::Device::Status::Failed);
        if(item.is_compatible("virtio,mmio")) {
            if(item.status() == platform::Device::Status::Bound) {
                found_virtio_bound = true;
            } else if(item.status() == platform::Device::Status::Absent) {
                found_virtio_absent = true;
            }
        }
    }
    KTEST_EXPECT(found_virtio_bound);
    KTEST_EXPECT(found_virtio_absent);

    // Verify LBA 0 contains the marker created by tools/lib/disk.ts.
    std::byte sector0[512]{};
    const auto res = blk->read_blocks(0, std::span<std::byte>{sector0, blk->block_size()});
    KTEST_ASSERT(res.has_value());
    KTEST_EXPECT_EQ(memcmp(sector0, DISK_MARKER, strlen(DISK_MARKER)), 0);
}

KTEST_CASE(block, write_readback_and_flush) {
    io::BlockDevice* const blk = scratch_block_device();
    KTEST_ASSERT(blk != nullptr);
    const std::size_t bsz = blk->block_size();
    const uint64_t bcnt = blk->block_count();

    // Error paths.
    std::byte small[64]{};
    const auto mis = blk->read_blocks(0, std::span<std::byte>{small, sizeof(small)});
    KTEST_ASSERT(!mis.has_value());
    KTEST_EXPECT_EQ(mis.error(), uapi::err::INVAL);

    std::byte one_block[512]{};
    const auto oob = blk->read_blocks(bcnt, std::span<std::byte>{one_block, bsz});
    KTEST_ASSERT(!oob.has_value());
    KTEST_EXPECT_EQ(oob.error(), uapi::err::INVAL);

    const auto ovf = blk->write_blocks(UINT64_MAX, std::span<const std::byte>{one_block, bsz});
    KTEST_ASSERT(!ovf.has_value());
    KTEST_EXPECT_EQ(ovf.error(), uapi::err::INVAL);

    KTEST_EXPECT(blk->read_blocks(0, {}).has_value());

    // Write and read back scratch LBAs [64, 68) (LBA 0 stays untouched).
    std::byte src[4 * 512]{};
    std::byte dst[4 * 512]{};
    fill_pattern(std::span<std::byte>{src, 4 * bsz}, 0x1122);

    KTEST_ASSERT(blk->write_blocks(64, std::span<const std::byte>{src, 4 * bsz}).has_value());
    KTEST_ASSERT(blk->flush().has_value());
    KTEST_ASSERT(blk->read_blocks(64, std::span<std::byte>{dst, 4 * bsz}).has_value());
    KTEST_EXPECT_EQ(memcmp(src, dst, 4 * bsz), 0);

    // High-half kernel heap buffer DMA translation round-trip.
    auto* heap_buf = static_cast<std::byte*>(heap::alloc(512));
    KTEST_ASSERT_NE(heap_buf, nullptr);
    fill_pattern(std::span<std::byte>{heap_buf, bsz}, 0x3344);
    KTEST_ASSERT(blk->write_blocks(68, std::span<const std::byte>{heap_buf, bsz}).has_value());
    memset(heap_buf, 0, bsz);
    KTEST_ASSERT(blk->read_blocks(68, std::span<std::byte>{heap_buf, bsz}).has_value());

    std::byte expected[512]{};
    fill_pattern(std::span<std::byte>{expected, bsz}, 0x3344);
    KTEST_EXPECT_EQ(memcmp(heap_buf, expected, bsz), 0);
    heap::free(heap_buf);
}

KTEST_CASE(block, scatter_gather_and_large_chunking) {
    io::BlockDevice* const blk = scratch_block_device();
    KTEST_ASSERT(blk != nullptr);
    const std::size_t bsz = blk->block_size();

    // Unaligned cross-page stack buffer exercises multi-page high-half kstack SG
    // while keeping total stack usage bounded (~4.2 KiB on the 16 KiB kstack).
    constexpr std::size_t STACK_BLOCKS = 8;
    const std::size_t stack_bytes = STACK_BLOCKS * bsz;
    if(stack_bytes <= 4096) {
        std::byte raw_buf[4096 + 137]{};
        const std::span<std::byte> sbuf{raw_buf + 137, stack_bytes};
        fill_pattern(sbuf, 0x7788);
        KTEST_ASSERT(blk->write_blocks(128, sbuf).has_value());
        memset(sbuf.data(), 0, stack_bytes);
        KTEST_ASSERT(blk->read_blocks(128, sbuf).has_value());
        for(std::size_t i = 0; i < stack_bytes; ++i) {
            const auto expected =
                static_cast<std::byte>((0x7788u * 131u + i * 17u + (i >> 8)) & 0xffu);
            KTEST_EXPECT_EQ(sbuf[i], expected);
        }
    }

    // > 64 KiB unaligned buffer exercises transparent chunking across descriptors.
    const std::span<std::byte> lsrc{g_large_src + LARGE_BUF_OFFSET, LARGE_BUF_SIZE};
    const std::span<std::byte> ldst{g_large_dst + LARGE_BUF_OFFSET, LARGE_BUF_SIZE};
    fill_pattern(lsrc, 0x99aa);
    memset(ldst.data(), 0, ldst.size());

    KTEST_ASSERT(blk->write_blocks(256, lsrc).has_value());
    KTEST_ASSERT(blk->flush().has_value());
    KTEST_ASSERT(blk->read_blocks(256, ldst).has_value());
    KTEST_EXPECT_EQ(memcmp(lsrc.data(), ldst.data(), LARGE_BUF_SIZE), 0);
}

class StubBlockDevice final : public io::BlockDevice {
public:
    StubBlockDevice() noexcept = default;

    [[nodiscard]] const io::block_info& info() const noexcept override {
        return m_info;
    }

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t, std::span<std::byte>) noexcept override {
        return std::unexpected(uapi::err::NOTSUP);
    }

    [[nodiscard]] Result<void> do_write_blocks(uint64_t,
                                               std::span<const std::byte>) noexcept override {
        return std::unexpected(uapi::err::NOTSUP);
    }

    [[nodiscard]] Result<void> do_flush() noexcept override {
        return std::unexpected(uapi::err::NOTSUP);
    }

private:
    io::block_info m_info{.block_size = 512,
                          .block_count = 4,
                          .read_only = false,
                          .supports_flush = true};
};

KTEST_CASE(block, registry_names_and_capacity) {
    dev::BlockRegistry<8> registry{};
    KTEST_EXPECT(registry.devices().empty());

    constexpr std::string_view EXPECTED_NAMES[dev::BlockRegistry<8>::CAPACITY] = {
        "blk0",
        "blk1",
        "blk2",
        "blk3",
        "blk4",
        "blk5",
        "blk6",
        "blk7",
    };

    StubBlockDevice disks[dev::BlockRegistry<8>::CAPACITY + 1]{};
    for(std::size_t i = 0; i < registry.CAPACITY; ++i) {
        const auto name = registry.attach(disks[i]);
        KTEST_ASSERT(name.has_value());
        KTEST_EXPECT_EQ(*name, EXPECTED_NAMES[i]);
        KTEST_EXPECT_EQ(registry.at(i), &disks[i]);
        KTEST_EXPECT_EQ(registry.find(*name), &disks[i]);
    }

    KTEST_EXPECT_EQ(registry.devices().size(), registry.CAPACITY);
    KTEST_EXPECT(!registry.attach(disks[registry.CAPACITY]).has_value());
    KTEST_EXPECT_EQ(registry.at(registry.CAPACITY), nullptr);
    KTEST_EXPECT_EQ(registry.find("blk99"), nullptr);
}

KTEST_SMP_CASE(block, smp_concurrent_io) {
    io::BlockDevice* const blk = scratch_block_device();
    KTEST_ASSERT(blk != nullptr);
    const std::size_t bsz = blk->block_size();
    const uint64_t self = cpuid();

    // Disjoint scratch region per hart starting at LBA 512.
    constexpr uint64_t STRIDE = 16;
    const uint64_t base_lba = 512 + self * STRIDE;
    const std::size_t io_bytes = 4 * bsz;

    std::byte src[4 * 512]{};
    std::byte dst[4 * 512]{};

    ktest::barrier();
    for(uint64_t round = 0; round < 6; ++round) {
        const uint64_t lba = base_lba + (round % 3) * 4;
        fill_pattern(std::span<std::byte>{src, io_bytes}, (self << 16) | round | 0x5500);
        memset(dst, 0, io_bytes);

        KTEST_ASSERT(blk->write_blocks(lba, std::span<const std::byte>{src, io_bytes}).has_value());
        if((round & 1u) == 0) {
            KTEST_ASSERT(blk->flush().has_value());
        }
        KTEST_ASSERT(blk->read_blocks(lba, std::span<std::byte>{dst, io_bytes}).has_value());
        KTEST_EXPECT_EQ(memcmp(src, dst, io_bytes), 0);
    }
    ktest::barrier();
}

}  // namespace
