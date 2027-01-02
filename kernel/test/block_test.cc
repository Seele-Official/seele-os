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

constexpr std::string_view DISK_MARKER = "HELLO-FROM-VIRTIO-DISK\n";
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

struct[[= ktest::suite{"block"}]] BlockSuite {
    [[ = ktest::test, = ktest::tag{"disk"} ]] static void probe_and_disk_marker() {
        KTEST_ASSERT(!dev::block_devices().empty());
        io::BlockDevice* const blk = scratch_block_device();
        KTEST_ASSERT_NE(blk, nullptr);
        if(blk == dev::find_block("blk1")) {
            KTEST_EXPECT_EQ(blk, dev::block_device(1));
        } else {
            KTEST_EXPECT_EQ(blk, dev::block_device(0));
        }
        KTEST_EXPECT_GE(blk->block_size(), 512u);
        KTEST_EXPECT_EQ(blk->total_bytes(), 1024 * 1024);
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
        KTEST_ASSERT_OK(res);
        const std::span<const std::byte> actual_marker{sector0, DISK_MARKER.size()};
        const std::span<const std::byte> expected_marker =
            std::as_bytes(std::span{DISK_MARKER.data(), DISK_MARKER.size()});
        KTEST_EXPECT_BYTES_EQ(actual_marker, expected_marker);
    }

    [[ = ktest::test, = ktest::tag{"disk"} ]] static void write_readback_and_flush() {
        io::BlockDevice* const blk = scratch_block_device();
        KTEST_ASSERT_NE(blk, nullptr);
        const std::size_t bsz = blk->block_size();
        const uint64_t bcnt = blk->block_count();

        // Error paths.
        std::byte small[64]{};
        KTEST_EXPECT_ERR(blk->read_blocks(0, std::span<std::byte>{small, sizeof(small)}),
                         uapi::err::INVAL);

        std::byte one_block[512]{};
        KTEST_EXPECT_ERR(blk->read_blocks(bcnt, std::span<std::byte>{one_block, bsz}),
                         uapi::err::INVAL);
        KTEST_EXPECT_ERR(blk->write_blocks(UINT64_MAX, std::span<const std::byte>{one_block, bsz}),
                         uapi::err::INVAL);
        KTEST_EXPECT_OK(blk->read_blocks(0, {}));

        // Write and read back scratch LBAs [64, 68) (LBA 0 stays untouched).
        std::byte src[4 * 512]{};
        std::byte dst[4 * 512]{};
        const std::span<std::byte> src_span{src, 4 * bsz};
        const std::span<std::byte> dst_span{dst, 4 * bsz};
        fill_pattern(src_span, 0x1122);

        KTEST_ASSERT_OK(blk->write_blocks(64, src_span));
        KTEST_ASSERT_OK(blk->flush());
        KTEST_ASSERT_OK(blk->read_blocks(64, dst_span));
        KTEST_EXPECT_BYTES_EQ(src_span, dst_span);

        // High-half kernel heap buffer DMA translation round-trip.
        struct HeapBufGuard {
            std::byte* ptr = nullptr;

            ~HeapBufGuard() noexcept {
                if(ptr != nullptr) {
                    heap::free(ptr);
                }
            }
        };

        HeapBufGuard heap_guard{static_cast<std::byte*>(heap::alloc(512))};
        KTEST_ASSERT_NE(heap_guard.ptr, nullptr);
        const std::span<std::byte> heap_span{heap_guard.ptr, bsz};
        fill_pattern(heap_span, 0x3344);
        KTEST_ASSERT_OK(blk->write_blocks(68, heap_span));
        memset(heap_guard.ptr, 0, bsz);
        KTEST_ASSERT_OK(blk->read_blocks(68, heap_span));

        std::byte expected[512]{};
        const std::span<std::byte> expected_span{expected, bsz};
        fill_pattern(expected_span, 0x3344);
        KTEST_EXPECT_BYTES_EQ(heap_span, expected_span);
    }

    [[ = ktest::test, = ktest::tag{"disk"} ]] static void scatter_gather_and_large_chunking() {
        io::BlockDevice* const blk = scratch_block_device();
        KTEST_ASSERT_NE(blk, nullptr);
        const std::size_t bsz = blk->block_size();

        // Unaligned cross-page stack buffer exercises multi-page high-half kstack SG
        // while keeping total stack usage bounded (~4.2 KiB on the 16 KiB kstack).
        constexpr std::size_t STACK_BLOCKS = 8;
        const std::size_t stack_bytes = STACK_BLOCKS * bsz;
        if(stack_bytes <= 4096) {
            std::byte raw_buf[4096 + 137]{};
            const std::span<std::byte> sbuf{raw_buf + 137, stack_bytes};
            fill_pattern(sbuf, 0x7788);
            KTEST_ASSERT_OK(blk->write_blocks(128, sbuf));
            memset(sbuf.data(), 0, stack_bytes);
            KTEST_ASSERT_OK(blk->read_blocks(128, sbuf));
            for(std::size_t i = 0; i < stack_bytes; ++i) {
                const auto expected =
                    static_cast<std::byte>((0x7788u * 131u + i * 17u + (i >> 8)) & 0xffu);
                KTEST_EXPECT_EQ(sbuf[i], expected, "offset={}", i);
            }
        }

        // > 64 KiB unaligned buffer exercises transparent chunking across descriptors.
        const std::span<std::byte> lsrc{g_large_src + LARGE_BUF_OFFSET, LARGE_BUF_SIZE};
        const std::span<std::byte> ldst{g_large_dst + LARGE_BUF_OFFSET, LARGE_BUF_SIZE};
        fill_pattern(lsrc, 0x99aa);
        memset(ldst.data(), 0, ldst.size());

        KTEST_ASSERT_OK(blk->write_blocks(256, lsrc));
        KTEST_ASSERT_OK(blk->flush());
        KTEST_ASSERT_OK(blk->read_blocks(256, ldst));
        KTEST_EXPECT_BYTES_EQ(lsrc, ldst);
    }

    [[= ktest::test]] static void registry_names_and_capacity() {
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
            KTEST_SCOPED_TRACE("slot={}", i);
            const auto name = registry.attach(disks[i]);
            KTEST_ASSERT_OK(name);
            KTEST_EXPECT_EQ(*name, EXPECTED_NAMES[i]);
            KTEST_EXPECT_EQ(registry.at(i), &disks[i]);
            KTEST_EXPECT_EQ(registry.find(*name), &disks[i]);
        }

        KTEST_EXPECT_EQ(registry.devices().size(), registry.CAPACITY);
        KTEST_EXPECT(!registry.attach(disks[registry.CAPACITY]).has_value());
        KTEST_EXPECT_EQ(registry.at(registry.CAPACITY), nullptr);
        KTEST_EXPECT_EQ(registry.find("blk99"), nullptr);
    }

    [[ = ktest::smp, = ktest::tag{"disk"} ]] static void smp_concurrent_io() {
        io::BlockDevice* const blk = scratch_block_device();
        KTEST_ASSERT_NE(blk, nullptr);
        const std::size_t bsz = blk->block_size();
        const uint64_t self = cpuid();

        // Disjoint scratch region per hart starting at LBA 512.
        constexpr uint64_t STRIDE = 16;
        const uint64_t base_lba = 512 + self * STRIDE;
        const std::size_t io_bytes = 4 * bsz;

        std::byte src[4 * 512]{};
        std::byte dst[4 * 512]{};
        const std::span<std::byte> src_span{src, io_bytes};
        const std::span<std::byte> dst_span{dst, io_bytes};

        KTEST_BARRIER();
        for(uint64_t round = 0; round < 6; ++round) {
            const uint64_t lba = base_lba + (round % 3) * 4;
            KTEST_SCOPED_TRACE("hart={} round={} lba={}", self, round, lba);
            fill_pattern(src_span, (self << 16) | round | 0x5500);
            memset(dst, 0, io_bytes);

            KTEST_ASSERT_OK(blk->write_blocks(lba, src_span));
            if((round & 1u) == 0) {
                KTEST_ASSERT_OK(blk->flush());
            }
            KTEST_ASSERT_OK(blk->read_blocks(lba, dst_span));
            KTEST_EXPECT_BYTES_EQ(src_span, dst_span);
        }
        KTEST_BARRIER();
    }
};

KTEST_SUITE(BlockSuite);

}  // namespace
