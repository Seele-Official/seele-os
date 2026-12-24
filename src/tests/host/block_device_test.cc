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
    EXPECT_EQ(ro_disk.info().total_bytes(), 16384u);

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

}  // namespace
