#pragma once

// Freestanding read-only GPT (GUID Partition Table) parser, UEFI GUID helpers,
// CRC32 utilities, and on-disk wire structs.
//
// Depends only on `io::BlockDevice` and freestanding utilities so the same
// wire definitions and parser are shared between the RV64GC kernel, host unit
// tests, and host disk-image tools (which provide their own GPT writer).

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include "io/block_device.h"
#include "util/ascii.h"
#include "util/fixed_string.h"
#include "util/format.h"
#include "util/result.h"

namespace dev {

static_assert(std::endian::native == std::endian::little,
              "dev::guid and dev::gpt wire structs require a little-endian architecture");

// 16-byte UEFI mixed-endian GUID value.
//
// Canonical text form "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX" maps:
//   - bytes [0..3]:  data1 (little-endian uint32)
//   - bytes [4..5]:  data2 (little-endian uint16)
//   - bytes [6..7]:  data3 (little-endian uint16)
//   - bytes [8..15]: data4 (big-endian byte sequence)
struct [[gnu::packed]] guid {
    std::array<uint8_t, 16> bytes{};

    [[nodiscard]] friend constexpr bool operator== (const guid&, const guid&) noexcept = default;
};

static_assert(sizeof(guid) == 16);
static_assert(alignof(guid) == 1);
static_assert(std::is_trivially_copyable_v<guid>);
static_assert(std::has_unique_object_representations_v<guid>);

[[nodiscard]] constexpr bool is_zero(const guid& value) noexcept {
    return value == guid{};
}

// Parse a 36-character RFC 4122 / UEFI GUID string into mixed-endian wire
// bytes. Returns std::nullopt on malformed length, hyphens, or hex digits.
[[nodiscard]] constexpr std::optional<guid> parse_guid(std::string_view text) noexcept {
    if(text.size() != 36 || text[8] != '-' || text[13] != '-' || text[18] != '-' ||
       text[23] != '-') {
        return std::nullopt;
    }

    // Wire byte index -> character offset of its two hex digits in `text`.
    constexpr std::array<std::size_t, 16> OFFSETS = {
        6,
        4,
        2,
        0,  // data1 (LE)
        11,
        9,  // data2 (LE)
        16,
        14,  // data3 (LE)
        19,
        21,  // data4[0..1] (BE)
        24,
        26,
        28,
        30,
        32,
        34,  // data4[2..7] (BE)
    };

    guid out{};
    for(std::size_t i = 0; i < 16; ++i) {
        const auto byte =
            ascii::parse_int<uint8_t>(std::string_view{text.data() + OFFSETS[i], 2}, 16);
        if(!byte) {
            return std::nullopt;
        }
        out.bytes[i] = *byte;
    }
    return out;
}

// Format a mixed-endian UEFI GUID into uppercase "XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX".
[[nodiscard]] constexpr FixedString<36> format_guid(const guid& value) noexcept {
    constexpr std::array<std::size_t, 16> WIRE_ORDER = {
        3,
        2,
        1,
        0,  // data1
        5,
        4,  // data2
        7,
        6,  // data3
        8,
        9,  // data4[0..1]
        10,
        11,
        12,
        13,
        14,
        15,  // data4[2..7]
    };

    FixedString<36> out{};
    for(std::size_t i = 0; i < 16; ++i) {
        if(i == 4 || i == 6 || i == 8 || i == 10) {
            (void)out.push_back('-');
        }
        const uint8_t b = value.bytes[WIRE_ORDER[i]];
        (void)out.push_back(ascii::to_digit(static_cast<uint8_t>(b >> 4), true));
        (void)out.push_back(ascii::to_digit(static_cast<uint8_t>(b & 0x0FU), true));
    }
    return out;
}

inline constexpr guid GUID_UNUSED{};
inline constexpr guid GUID_EFI_SYSTEM = parse_guid("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").value();
inline constexpr guid GUID_RISCV64_ROOT =
    parse_guid("72EC70A6-CF74-40E6-BD49-4BDA08E8F224").value();

static_assert(is_zero(GUID_UNUSED));
static_assert(!is_zero(GUID_EFI_SYSTEM));
static_assert(format_guid(GUID_EFI_SYSTEM) == "C12A7328-F81F-11D2-BA4B-00A0C93EC93B");
static_assert(format_guid(GUID_RISCV64_ROOT) == "72EC70A6-CF74-40E6-BD49-4BDA08E8F224");

namespace gpt {

inline constexpr std::size_t MAX_PARTITIONS = 16;
inline constexpr uint64_t SIGNATURE = 0x5452415020494645ULL;  // "EFI PART"
inline constexpr uint32_t REVISION_1_0 = 0x00010000U;
inline constexpr uint32_t HEADER_SIZE = 92;
inline constexpr uint32_t ENTRY_SIZE = 128;
inline constexpr uint32_t DEFAULT_ENTRY_COUNT = 128;
inline constexpr uint16_t MBR_SIGNATURE = 0xAA55U;
inline constexpr uint8_t MBR_TYPE_PROTECTIVE_GPT = 0xEEU;

// On-disk MBR partition entry (16 bytes, little-endian).
struct [[gnu::packed]] mbr_partition_entry {
    uint8_t status = 0;
    uint8_t first_chs[3]{};
    uint8_t type = 0;
    uint8_t last_chs[3]{};
    uint32_t first_lba = 0;
    uint32_t sector_count = 0;
};

// On-disk protective MBR sector at LBA 0 (512 bytes, little-endian).
struct [[gnu::packed]] protective_mbr {
    uint8_t boot_code[446]{};
    mbr_partition_entry partitions[4]{};
    uint16_t signature = 0;
};

// On-disk GPT header at LBA 1 (primary) and last LBA (backup) (92 bytes).
struct [[gnu::packed]] gpt_header {
    uint64_t signature = 0;
    uint32_t revision = 0;
    uint32_t header_size = 0;
    uint32_t header_crc32 = 0;
    uint32_t reserved = 0;
    uint64_t my_lba = 0;
    uint64_t alternate_lba = 0;
    uint64_t first_usable_lba = 0;
    uint64_t last_usable_lba = 0;
    guid disk_guid{};
    uint64_t partition_entry_lba = 0;
    uint32_t num_partition_entries = 0;
    uint32_t size_of_partition_entry = 0;
    uint32_t partition_entry_array_crc32 = 0;
};

// On-disk GPT partition entry (128 bytes, naturally aligned little-endian).
struct gpt_entry {
    guid type_guid{};
    guid unique_guid{};
    uint64_t starting_lba = 0;
    uint64_t ending_lba = 0;
    uint64_t attributes = 0;
    uint16_t name[36]{};
};

static_assert(sizeof(mbr_partition_entry) == 16);
static_assert(sizeof(protective_mbr) == 512);
static_assert(sizeof(gpt_header) == HEADER_SIZE);
static_assert(offsetof(gpt_header, header_crc32) == 16);
static_assert(sizeof(gpt_entry) == ENTRY_SIZE);
static_assert(std::is_trivially_copyable_v<protective_mbr>);
static_assert(std::is_trivially_copyable_v<gpt_header>);
static_assert(std::is_trivially_copyable_v<gpt_entry>);

// Parsed partition descriptor returned by `gpt::parse()`.
struct partition {
    uint32_t index = 0;
    guid type_guid{};
    guid part_guid{};
    uint64_t first_lba = 0;
    uint64_t last_lba = 0;  // inclusive
    uint64_t attributes = 0;
    FixedString<36> name{};
};

// Parsed GPT table snapshot.
struct table {
    guid disk_guid{};
    uint64_t first_usable_lba = 0;
    uint64_t last_usable_lba = 0;
    std::size_t count = 0;
    std::array<partition, MAX_PARTITIONS> partitions{};
};

[[nodiscard]] constexpr uint64_t block_count(const partition& part) noexcept {
    return (part.last_lba >= part.first_lba) ? (part.last_lba - part.first_lba + 1) : 0;
}

[[nodiscard]] constexpr std::span<const partition> entries(const table& tbl) noexcept {
    return std::span<const partition>{tbl.partitions.data(), tbl.count};
}

// Create a non-owning `io::PartitionBlockDevice` covering `[part.first_lba, part.last_lba]`.
// Returns `uapi::err::INVAL` if the range is empty or exceeds `disk.block_count()`.
[[nodiscard]] inline Result<io::PartitionBlockDevice>
    slice_partition(io::BlockDevice& disk,
                    const partition& part,
                    bool force_read_only = false) noexcept {
    return io::PartitionBlockDevice::make(disk, part.first_lba, block_count(part), force_read_only);
}

// Incremental IEEE 802.3 CRC32 (polynomial 0xEDB88320). Pass `running = 0` for
// the first chunk and feed the returned value into subsequent chunks.
[[nodiscard]] uint32_t crc32_update(uint32_t running, std::span<const std::byte> data) noexcept;

[[nodiscard]] inline uint32_t crc32(std::span<const std::byte> data) noexcept {
    return crc32_update(0, data);
}

// Read and validate the protective MBR (LBA 0), primary GPT header (LBA 1),
// and primary partition entry array on `disk`. Rejects corrupted CRCs, invalid
// bounds, or overlapping partitions with `uapi::err::INVAL`.
[[nodiscard]] Result<table> parse(io::BlockDevice& disk) noexcept;

}  // namespace gpt
}  // namespace dev

template <>
struct formatter<dev::guid> : formatter<std::string_view> {
    constexpr void format(const dev::guid& value, FormatSink& out) const noexcept {
        formatter<std::string_view>::format(dev::format_guid(value).view(), out);
    }
};

static_assert(formattable<dev::guid>);
