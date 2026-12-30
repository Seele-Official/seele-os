#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

#include "dev/block_device.h"
#include "dev/gpt.h"
#include "uapi/syscall.h"
#include "util/format.h"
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

    std::vector<std::byte>& raw() noexcept {
        return m_data;
    }

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t lba,
                                              std::span<std::byte> out) noexcept override {
        const std::size_t off = static_cast<std::size_t>(lba) * m_info.block_size;
        std::memcpy(out.data(), m_data.data() + off, out.size());
        return {};
    }

    [[nodiscard]] Result<void> do_write_blocks(uint64_t lba,
                                               std::span<const std::byte> data) noexcept override {
        const std::size_t off = static_cast<std::size_t>(lba) * m_info.block_size;
        std::memcpy(m_data.data() + off, data.data(), data.size());
        return {};
    }

    [[nodiscard]] Result<void> do_flush() noexcept override {
        return {};
    }

private:
    dev::block_info m_info{};
    std::vector<std::byte> m_data{};
};

struct FixturePartition {
    dev::guid type_guid{};
    dev::guid part_guid{};
    uint64_t first_lba = 0;
    uint64_t last_lba = 0;
    uint64_t attributes = 0;
    std::string_view name{};
};

// Minimal synthetic primary GPT fixture stamped directly into `disk.raw()` so
// read-only `dev::gpt::parse()` tests do not depend on a separate C++ writer.
void write_primary_gpt_fixture(
    RamBlockDevice& disk,
    std::span<const FixturePartition> parts,
    dev::guid disk_guid = dev::parse_guid("11223344-5566-4778-899A-AABBCCDDEEFF").value()) {
    const uint32_t sector_size = disk.block_size();
    const uint64_t total_blocks = disk.block_count();
    const uint64_t entries_bytes =
        static_cast<uint64_t>(dev::gpt::DEFAULT_ENTRY_COUNT) * dev::gpt::ENTRY_SIZE;
    const uint64_t entry_sectors = (entries_bytes + sector_size - 1) / sector_size;
    std::fill(disk.raw().begin(), disk.raw().end(), std::byte{0});

    // LBA 0: protective MBR.
    const dev::gpt::protective_mbr mbr{
        .partitions =
            {
                         dev::gpt::mbr_partition_entry{
                    .first_chs = {0x00U, 0x02U, 0x00U},
                    .type = dev::gpt::MBR_TYPE_PROTECTIVE_GPT,
                    .last_chs = {0xFFU, 0xFFU, 0xFFU},
                    .first_lba = 1,
                    .sector_count = static_cast<uint32_t>(total_blocks - 1),
                }, },
        .signature = dev::gpt::MBR_SIGNATURE,
    };
    std::memcpy(disk.raw().data(), &mbr, sizeof(mbr));

    // LBA 2..: primary partition entry array.
    const std::size_t entries_off = static_cast<std::size_t>(2) * sector_size;
    for(std::size_t i = 0; i < parts.size(); ++i) {
        const FixturePartition& spec = parts[i];
        dev::gpt::gpt_entry raw{};
        raw.type_guid = spec.type_guid;
        raw.unique_guid = spec.part_guid;
        raw.starting_lba = spec.first_lba;
        raw.ending_lba = spec.last_lba;
        raw.attributes = spec.attributes;
        for(std::size_t c = 0; c < spec.name.size() && c < 36; ++c) {
            raw.name[c] = static_cast<uint16_t>(static_cast<unsigned char>(spec.name[c]));
        }
        std::memcpy(disk.raw().data() + entries_off + i * dev::gpt::ENTRY_SIZE, &raw, sizeof(raw));
    }

    const uint32_t entries_crc =
        dev::gpt::crc32(std::span<const std::byte>{disk.raw().data() + entries_off, entries_bytes});

    // LBA 1: primary GPT header.
    dev::gpt::gpt_header primary{
        .signature = dev::gpt::SIGNATURE,
        .revision = dev::gpt::REVISION_1_0,
        .header_size = dev::gpt::HEADER_SIZE,
        .reserved = 0,
        .my_lba = 1,
        .alternate_lba = total_blocks - 1,
        .first_usable_lba = 2 + entry_sectors,
        .last_usable_lba = total_blocks - 2 - entry_sectors,
        .disk_guid = disk_guid,
        .partition_entry_lba = 2,
        .num_partition_entries = dev::gpt::DEFAULT_ENTRY_COUNT,
        .size_of_partition_entry = dev::gpt::ENTRY_SIZE,
        .partition_entry_array_crc32 = entries_crc,
    };
    primary.header_crc32 = dev::gpt::crc32(std::as_bytes(std::span{&primary, 1}));
    std::memcpy(disk.raw().data() + sector_size, &primary, sizeof(primary));
}

void recompute_primary_crcs(RamBlockDevice& disk) {
    dev::gpt::gpt_header hdr{};
    std::memcpy(&hdr, disk.raw().data() + 512, sizeof(hdr));
    const std::size_t entries_off = static_cast<std::size_t>(hdr.partition_entry_lba) * 512;
    const std::size_t entries_len =
        static_cast<std::size_t>(hdr.num_partition_entries) * hdr.size_of_partition_entry;
    hdr.partition_entry_array_crc32 =
        dev::gpt::crc32(std::span<const std::byte>{disk.raw().data() + entries_off, entries_len});
    hdr.header_crc32 = 0;
    std::array<std::byte, dev::gpt::HEADER_SIZE> raw_hdr{};
    std::memcpy(raw_hdr.data(), &hdr, sizeof(hdr));
    hdr.header_crc32 = dev::gpt::crc32(raw_hdr);
    std::memcpy(disk.raw().data() + 512, &hdr, sizeof(hdr));
}

TEST(GptTest, GuidParseFormatAndWireOrder) {
    EXPECT_TRUE(dev::is_zero(dev::GUID_UNUSED));

    const auto lower = dev::parse_guid("c12a7328-f81f-11d2-ba4b-00a0c93ec93b");
    ASSERT_TRUE(lower.has_value());
    EXPECT_EQ(*lower, dev::GUID_EFI_SYSTEM);

    // Verify UEFI mixed-endian wire layout for EFI System Partition GUID.
    const std::array<uint8_t, 16> expected_esp = {
        0x28,
        0x73,
        0x2A,
        0xC1,  // C12A7328 (LE)
        0x1F,
        0xF8,  // F81F (LE)
        0xD2,
        0x11,  // 11D2 (LE)
        0xBA,
        0x4B,  // BA4B (BE)
        0x00,
        0xA0,
        0xC9,
        0x3E,
        0xC9,
        0x3B,  // 00A0C93EC93B (BE)
    };
    EXPECT_EQ(dev::GUID_EFI_SYSTEM.bytes, expected_esp);
    EXPECT_EQ(dev::format_guid(*lower), "C12A7328-F81F-11D2-BA4B-00A0C93EC93B");

    // Verify `::formatter<dev::guid>` works with `format_to` (including width/alignment).
    std::array<char, 64> fmt_buf{};
    const std::size_t n = ::format_to(std::span<char>{fmt_buf}, "guid={}", dev::GUID_EFI_SYSTEM);
    EXPECT_EQ(std::string_view(fmt_buf.data(), n), "guid=C12A7328-F81F-11D2-BA4B-00A0C93EC93B");
    const std::size_t aligned_n =
        ::format_to(std::span<char>{fmt_buf}, "{:>40}", dev::GUID_EFI_SYSTEM);
    EXPECT_EQ(std::string_view(fmt_buf.data(), aligned_n),
              "    C12A7328-F81F-11D2-BA4B-00A0C93EC93B");

    const auto root = dev::parse_guid("72EC70A6-CF74-40E6-BD49-4BDA08E8F224");
    ASSERT_TRUE(root.has_value());
    EXPECT_EQ(*root, dev::GUID_RISCV64_ROOT);

    // Malformed strings are rejected.
    EXPECT_FALSE(dev::parse_guid("").has_value());
    EXPECT_FALSE(dev::parse_guid("C12A7328F81F11D2BA4B00A0C93EC93B").has_value());
    EXPECT_FALSE(dev::parse_guid("C12A7328-F81F-11D2-BA4B-00A0C93EC93G").has_value());
    EXPECT_FALSE(dev::parse_guid("C12A7328_F81F-11D2-BA4B-00A0C93EC93B").has_value());
}

TEST(GptTest, ParsePrimaryGptHeaderAndEntries) {
    RamBlockDevice disk{512, 8192};  // 4 MiB
    const auto custom_disk_guid = dev::parse_guid("11223344-5566-4778-899A-AABBCCDDEEFF").value();
    const auto esp_part_guid = dev::parse_guid("01020304-0506-4708-890A-0B0C0D0E0F10").value();
    const auto root_part_guid = dev::parse_guid("21222324-2526-4728-892A-2B2C2D2E2F30").value();

    const std::array<FixturePartition, 2> specs = {
        {
         {
                .type_guid = dev::GUID_EFI_SYSTEM,
                .part_guid = esp_part_guid,
                .first_lba = 2048,
                .last_lba = 4095,
                .attributes = 0x1ULL,
                .name = "esp",
            }, {
                .type_guid = dev::GUID_RISCV64_ROOT,
                .part_guid = root_part_guid,
                .first_lba = 4096,
                .last_lba = 8000,
                .attributes = 0,
                .name = "rootfs",
            }, }
    };

    write_primary_gpt_fixture(disk, specs, custom_disk_guid);

    const auto parsed = dev::gpt::parse(disk);
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_EQ(parsed->disk_guid, custom_disk_guid);
    EXPECT_EQ(parsed->first_usable_lba, 34u);
    EXPECT_EQ(parsed->last_usable_lba, 8192u - 34u);
    ASSERT_EQ(parsed->count, 2u);

    const auto parts = dev::gpt::entries(*parsed);
    const auto p0 = parts[0];
    EXPECT_EQ(p0.index, 0u);
    EXPECT_EQ(p0.type_guid, dev::GUID_EFI_SYSTEM);
    EXPECT_EQ(p0.part_guid, esp_part_guid);
    EXPECT_EQ(p0.first_lba, 2048u);
    EXPECT_EQ(p0.last_lba, 4095u);
    EXPECT_EQ(dev::gpt::block_count(p0), 2048u);
    EXPECT_EQ(p0.attributes, 0x1ULL);
    EXPECT_EQ(p0.name, "esp");

    const auto p1 = parts[1];
    EXPECT_EQ(p1.index, 1u);
    EXPECT_EQ(p1.type_guid, dev::GUID_RISCV64_ROOT);
    EXPECT_EQ(p1.part_guid, root_part_guid);
    EXPECT_EQ(p1.first_lba, 4096u);
    EXPECT_EQ(p1.last_lba, 8000u);
    EXPECT_EQ(dev::gpt::block_count(p1), 3905u);
    EXPECT_EQ(p1.name, "rootfs");
}

TEST(GptTest, ParseFourKiBSectorGpt) {
    RamBlockDevice disk{4096, 64};  // 256 KiB with 4 KiB sectors
    // 128 entries * 128 B = 16384 B = 4 sectors -> first_usable_lba = 6, last_usable_lba = 58.
    const std::array<FixturePartition, 1> specs = {
        {
         {
                .type_guid = dev::GUID_RISCV64_ROOT,
                .part_guid = dev::GUID_UNUSED,
                .first_lba = 8,
                .last_lba = 55,
                .attributes = 0,
                .name = "root4k",
            }, }
    };

    write_primary_gpt_fixture(disk, specs);
    const auto parsed = dev::gpt::parse(disk);
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    EXPECT_FALSE(dev::is_zero(parsed->disk_guid));
    EXPECT_EQ(parsed->first_usable_lba, 6u);
    EXPECT_EQ(parsed->last_usable_lba, 58u);
    ASSERT_EQ(parsed->count, 1u);
    EXPECT_EQ(dev::gpt::entries(*parsed)[0].name, "root4k");
    EXPECT_EQ(dev::gpt::block_count(dev::gpt::entries(*parsed)[0]), 48u);
}

TEST(GptTest, SlicePartitionFromParsedGpt) {
    RamBlockDevice disk{512, 2048};
    const std::array<FixturePartition, 2> specs = {
        {
         {
                .type_guid = dev::GUID_EFI_SYSTEM,
                .first_lba = 64,
                .last_lba = 127,
                .name = "p1",
            }, {
                .type_guid = dev::GUID_RISCV64_ROOT,
                .first_lba = 128,
                .last_lba = 255,
                .name = "p2",
            }, }
    };
    write_primary_gpt_fixture(disk, specs);
    const auto table = dev::gpt::parse(disk);
    ASSERT_TRUE(table.has_value());

    const auto parts = dev::gpt::entries(*table);
    auto p1 = dev::gpt::slice_partition(disk, parts[0]);
    auto p2 = dev::gpt::slice_partition(disk, parts[1]);
    ASSERT_TRUE(p1.has_value());
    ASSERT_TRUE(p2.has_value());
    EXPECT_EQ(p1->first_lba(), 64u);
    EXPECT_EQ(p1->block_count(), 64u);
    EXPECT_EQ(p2->first_lba(), 128u);
    EXPECT_EQ(p2->block_count(), 128u);

    // Inverted partition bounds fail cleanly with INVAL.
    dev::gpt::partition inverted{};
    inverted.first_lba = 100;
    inverted.last_lba = 99;
    EXPECT_EQ(dev::gpt::slice_partition(disk, inverted).error(), uapi::err::INVAL);

    std::array<std::byte, 512> pat1{};
    std::array<std::byte, 512> pat2{};
    pat1.fill(std::byte{0xA5});
    pat2.fill(std::byte{0x5A});

    ASSERT_TRUE(p1->write_blocks(0, pat1).has_value());
    ASSERT_TRUE(p2->write_blocks(0, pat2).has_value());

    // Verify local LBA 0 landed at each partition's starting LBA on the parent disk.
    std::array<std::byte, 512> verify{};
    ASSERT_TRUE(disk.read_blocks(64, verify).has_value());
    EXPECT_EQ(verify, pat1);
    ASSERT_TRUE(disk.read_blocks(128, verify).has_value());
    EXPECT_EQ(verify, pat2);

    // Forced read-only slice rejects writes with ROFS while allowing reads.
    auto ro_p1 = dev::gpt::slice_partition(disk, parts[0], true);
    ASSERT_TRUE(ro_p1.has_value());
    EXPECT_TRUE(ro_p1->is_read_only());
    EXPECT_EQ(ro_p1->write_blocks(0, pat2).error(), uapi::err::ROFS);
    ASSERT_TRUE(ro_p1->read_blocks(0, verify).has_value());
    EXPECT_EQ(verify, pat1);
}

TEST(GptTest, ParseRejectsCorruptedCrcsBoundsAndOverlaps) {
    const std::array<FixturePartition, 2> specs = {
        {
         {.type_guid = dev::GUID_EFI_SYSTEM, .first_lba = 64, .last_lba = 127, .name = "a"},
         {.type_guid = dev::GUID_RISCV64_ROOT, .first_lba = 128, .last_lba = 255, .name = "b"},
         }
    };

    auto make_valid_disk = [&]() {
        RamBlockDevice disk{512, 1024};
        write_primary_gpt_fixture(disk, specs);
        return disk;
    };

    // 1. Corrupted MBR signature.
    {
        auto disk = make_valid_disk();
        disk.raw()[510] = std::byte{0x00};
        EXPECT_EQ(dev::gpt::parse(disk).error(), uapi::err::INVAL);
    }

    // 2. Corrupted protective MBR partition type.
    {
        auto disk = make_valid_disk();
        disk.raw()[446 + 4] = std::byte{0x83};
        EXPECT_EQ(dev::gpt::parse(disk).error(), uapi::err::INVAL);
    }

    // 3. Corrupted header CRC (single bit flip in header).
    {
        auto disk = make_valid_disk();
        disk.raw()[512 + 56] ^= std::byte{0x01};
        EXPECT_EQ(dev::gpt::parse(disk).error(), uapi::err::INVAL);
    }

    // 4. Corrupted partition entry array CRC (single bit flip in entry sector).
    {
        auto disk = make_valid_disk();
        disk.raw()[2 * 512 + 48] ^= std::byte{0x01};
        EXPECT_EQ(dev::gpt::parse(disk).error(), uapi::err::INVAL);
    }

    // 5. Out-of-bounds partition entry even with valid recomputed CRCs.
    {
        auto disk = make_valid_disk();
        dev::gpt::gpt_entry entry{};
        std::memcpy(&entry, disk.raw().data() + 2 * 512, sizeof(entry));
        entry.ending_lba = 1023;  // past last_usable_lba
        std::memcpy(disk.raw().data() + 2 * 512, &entry, sizeof(entry));
        recompute_primary_crcs(disk);
        EXPECT_EQ(dev::gpt::parse(disk).error(), uapi::err::INVAL);
    }

    // 6. Overlapping partition entries even with valid recomputed CRCs.
    {
        auto disk = make_valid_disk();
        dev::gpt::gpt_entry entry{};
        std::memcpy(&entry, disk.raw().data() + 2 * 512 + 128, sizeof(entry));
        entry.starting_lba = 120;  // overlaps [64, 127]
        std::memcpy(disk.raw().data() + 2 * 512 + 128, &entry, sizeof(entry));
        recompute_primary_crcs(disk);
        EXPECT_EQ(dev::gpt::parse(disk).error(), uapi::err::INVAL);
    }
}

}  // namespace
