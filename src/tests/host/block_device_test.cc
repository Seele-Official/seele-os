#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "dev/block_device.h"
#include "uapi/syscall.h"
#include <gtest/gtest.h>

namespace {

class RamBlockDevice final : public dev::BlockDevice {
public:
    RamBlockDevice(uint32_t block_size,
                   uint64_t block_count,
                   bool read_only = false,
                   bool supports_flush = true) :
        m_info{.block_size = block_size,
               .block_count = block_count,
               .read_only = read_only,
               .supports_flush = supports_flush},
        m_data(block_size * block_count) {}

    [[nodiscard]] const dev::block_info& info() const noexcept override {
        return m_info;
    }

    uint32_t read_calls = 0;
    uint32_t write_calls = 0;
    uint32_t flush_calls = 0;

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t lba,
                                              std::span<std::byte> out) noexcept override {
        ++read_calls;
        const std::size_t off = static_cast<std::size_t>(lba) * m_info.block_size;
        std::memcpy(out.data(), m_data.data() + off, out.size());
        return {};
    }

    [[nodiscard]] Result<void> do_write_blocks(uint64_t lba,
                                               std::span<const std::byte> data) noexcept override {
        ++write_calls;
        const std::size_t off = static_cast<std::size_t>(lba) * m_info.block_size;
        std::memcpy(m_data.data() + off, data.data(), data.size());
        return {};
    }

    [[nodiscard]] Result<void> do_flush() noexcept override {
        ++flush_calls;
        return {};
    }

private:
    dev::block_info m_info{};
    std::vector<std::byte> m_data{};
};

TEST(BlockDeviceTest, NviValidationAndIo) {
    RamBlockDevice disk{512, 8, false, true};
    std::array<std::byte, 1024> src{};
    std::array<std::byte, 1024> dst{};
    for(std::size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<std::byte>((i * 31 + 7) & 0xffu);
    }

    // Empty spans succeed without invoking backend hooks.
    EXPECT_TRUE(disk.read_blocks(0, {}).has_value());
    EXPECT_TRUE(disk.write_blocks(8, {}).has_value());
    EXPECT_EQ(disk.read_calls, 0u);
    EXPECT_EQ(disk.write_calls, 0u);

    // Unaligned lengths fail with INVAL.
    const auto bad_read = disk.read_blocks(0, std::span<std::byte>{dst.data(), 511});
    ASSERT_FALSE(bad_read.has_value());
    EXPECT_EQ(bad_read.error(), uapi::err::INVAL);

    const auto bad_write = disk.write_blocks(0, std::span<const std::byte>{src.data(), 100});
    ASSERT_FALSE(bad_write.has_value());
    EXPECT_EQ(bad_write.error(), uapi::err::INVAL);

    // Out-of-bounds and uint64 overflow fail with INVAL.
    const auto oob = disk.read_blocks(7, dst);
    ASSERT_FALSE(oob.has_value());
    EXPECT_EQ(oob.error(), uapi::err::INVAL);

    const auto overflow = disk.write_blocks(UINT64_MAX, src);
    ASSERT_FALSE(overflow.has_value());
    EXPECT_EQ(overflow.error(), uapi::err::INVAL);

    // Valid write/flush/read round-trip.
    ASSERT_TRUE(disk.write_blocks(2, src).has_value());
    ASSERT_TRUE(disk.flush().has_value());
    ASSERT_TRUE(disk.read_blocks(2, dst).has_value());
    EXPECT_EQ(src, dst);
    EXPECT_EQ(disk.write_calls, 1u);
    EXPECT_EQ(disk.flush_calls, 1u);
    EXPECT_EQ(disk.read_calls, 1u);
}

TEST(BlockDeviceTest, ReadOnlyNoFlushAndCustomBlockSize) {
    RamBlockDevice ro_disk{4096, 4, true, false};
    std::array<std::byte, 4096> buf{};

    EXPECT_EQ(ro_disk.block_size(), 4096u);
    EXPECT_EQ(ro_disk.block_count(), 4u);
    EXPECT_EQ(ro_disk.total_bytes(), 16384u);

    // Invalid/unaligned/out-of-bounds writes fail with INVAL before ROFS.
    const auto mis_wr = ro_disk.write_blocks(0, std::span<const std::byte>{buf.data(), 512});
    ASSERT_FALSE(mis_wr.has_value());
    EXPECT_EQ(mis_wr.error(), uapi::err::INVAL);
    const auto oob_wr = ro_disk.write_blocks(4, buf);
    ASSERT_FALSE(oob_wr.has_value());
    EXPECT_EQ(oob_wr.error(), uapi::err::INVAL);

    // Writing to a read-only device returns ROFS (including empty write).
    const auto wr = ro_disk.write_blocks(0, buf);
    ASSERT_FALSE(wr.has_value());
    EXPECT_EQ(wr.error(), uapi::err::ROFS);
    const auto wr_empty = ro_disk.write_blocks(0, {});
    ASSERT_FALSE(wr_empty.has_value());
    EXPECT_EQ(wr_empty.error(), uapi::err::ROFS);
    EXPECT_EQ(ro_disk.write_calls, 0u);

    // Flush on a device without flush support succeeds without calling backend.
    EXPECT_TRUE(ro_disk.flush().has_value());
    EXPECT_EQ(ro_disk.flush_calls, 0u);

    // 512-byte read is misaligned for a 4096-byte logical block device.
    const auto mis = ro_disk.read_blocks(0, std::span<std::byte>{buf.data(), 512});
    ASSERT_FALSE(mis.has_value());
    EXPECT_EQ(mis.error(), uapi::err::INVAL);

    EXPECT_TRUE(ro_disk.read_blocks(3, buf).has_value());
    EXPECT_EQ(ro_disk.read_calls, 1u);
}

TEST(BlockDeviceTest, RegistryAssignsNamesAndEnforcesCapacity) {
    dev::reset_block_devices_for_test();
    std::vector<RamBlockDevice> disks;
    disks.reserve(dev::MAX_BLOCK_DEVICES + 1);
    for(std::size_t i = 0; i < dev::MAX_BLOCK_DEVICES + 1; ++i) {
        disks.emplace_back(512, 4);
    }

    for(std::size_t i = 0; i < dev::MAX_BLOCK_DEVICES; ++i) {
        const auto name = dev::attach(disks[i]);
        ASSERT_TRUE(name.has_value());
        EXPECT_EQ(*name, "blk" + std::to_string(i));
        EXPECT_EQ(dev::block_device(i), &disks[i]);
        EXPECT_EQ(dev::find_block(*name), &disks[i]);
    }

    EXPECT_EQ(dev::block_devices().size(), dev::MAX_BLOCK_DEVICES);
    EXPECT_FALSE(dev::attach(disks[dev::MAX_BLOCK_DEVICES]).has_value());
    EXPECT_EQ(dev::block_device(dev::MAX_BLOCK_DEVICES), nullptr);
    EXPECT_EQ(dev::find_block("blk99"), nullptr);

    dev::reset_block_devices_for_test();
    EXPECT_TRUE(dev::block_devices().empty());
}

TEST(BlockDeviceTest, PartitionBlockDeviceSlicingBoundsReadOnlyAndFlush) {
    RamBlockDevice disk{512, 256, false, true};

    // Checked factory rejects empty, out-of-bounds, and overflowing ranges.
    EXPECT_EQ(dev::PartitionBlockDevice::make(disk, 0, 0).error(), uapi::err::INVAL);
    EXPECT_EQ(dev::PartitionBlockDevice::make(disk, 256, 1).error(), uapi::err::INVAL);
    EXPECT_EQ(dev::PartitionBlockDevice::make(disk, 200, 57).error(), uapi::err::INVAL);
    EXPECT_EQ(dev::PartitionBlockDevice::make(disk, UINT64_MAX, 1).error(), uapi::err::INVAL);

    auto slice_a = dev::PartitionBlockDevice::make(disk, 16, 32);
    auto slice_b = dev::PartitionBlockDevice::make(disk, 64, 48);
    ASSERT_TRUE(slice_a.has_value());
    ASSERT_TRUE(slice_b.has_value());
    EXPECT_EQ(slice_a->first_lba(), 16u);
    EXPECT_EQ(slice_a->block_count(), 32u);
    EXPECT_EQ(slice_a->total_bytes(), 32u * 512u);
    EXPECT_EQ(&slice_a->parent(), &disk);
    EXPECT_FALSE(slice_a->is_read_only());
    EXPECT_TRUE(slice_a->supports_flush());

    std::array<std::byte, 512> pat_a{};
    std::array<std::byte, 512> pat_b{};
    pat_a.fill(std::byte{0xA5});
    pat_b.fill(std::byte{0x5A});

    ASSERT_TRUE(slice_a->write_blocks(0, pat_a).has_value());
    ASSERT_TRUE(slice_b->write_blocks(1, pat_b).has_value());

    // Verify local LBAs translated into the expected parent disk LBAs.
    std::array<std::byte, 512> verify{};
    ASSERT_TRUE(disk.read_blocks(16, verify).has_value());
    EXPECT_EQ(verify, pat_a);
    ASSERT_TRUE(disk.read_blocks(65, verify).has_value());
    EXPECT_EQ(verify, pat_b);

    // Out-of-bounds access relative to slice length fails with INVAL.
    EXPECT_EQ(slice_a->read_blocks(32, verify).error(), uapi::err::INVAL);
    EXPECT_EQ(slice_a->write_blocks(32, pat_a).error(), uapi::err::INVAL);

    // Forced read-only override rejects writes with ROFS while allowing reads.
    auto ro_slice = dev::PartitionBlockDevice::make(disk, 16, 32, true);
    ASSERT_TRUE(ro_slice.has_value());
    EXPECT_TRUE(ro_slice->is_read_only());
    EXPECT_EQ(ro_slice->write_blocks(0, pat_b).error(), uapi::err::ROFS);
    ASSERT_TRUE(ro_slice->read_blocks(0, verify).has_value());
    EXPECT_EQ(verify, pat_a);

    // Parent read-only status propagates even when force_read_only is false.
    RamBlockDevice ro_parent{512, 64, true, false};
    auto inherited_ro = dev::PartitionBlockDevice::make(ro_parent, 8, 16, false);
    ASSERT_TRUE(inherited_ro.has_value());
    EXPECT_TRUE(inherited_ro->is_read_only());
    EXPECT_FALSE(inherited_ro->supports_flush());
    EXPECT_EQ(inherited_ro->write_blocks(0, pat_a).error(), uapi::err::ROFS);
    ASSERT_TRUE(inherited_ro->flush().has_value());
    EXPECT_EQ(ro_parent.flush_calls, 0u);

    // Flush forwards to the parent when supported.
    const uint32_t flushes_before = disk.flush_calls;
    ASSERT_TRUE(slice_a->flush().has_value());
    EXPECT_EQ(disk.flush_calls, flushes_before + 1u);
}

}  // namespace
