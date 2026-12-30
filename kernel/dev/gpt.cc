#include "dev/gpt.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string.h>

#include "uapi/syscall.h"
#include "util/ascii.h"

namespace dev::gpt {

namespace {

constexpr uint32_t MIN_SECTOR_SIZE = 512;
constexpr uint32_t MAX_SECTOR_SIZE = 4096;

[[nodiscard]] constexpr bool is_supported_sector_size(uint32_t size) noexcept {
    // Avoid `std::has_single_bit`, which can lower to libgcc `__popcountdi2` at -O0.
    return size >= MIN_SECTOR_SIZE && size <= MAX_SECTOR_SIZE && (size & (size - 1)) == 0;
}

// 16-entry nibble table for IEEE 802.3 CRC32 (reflected polynomial 0xEDB88320).
constexpr std::array<uint32_t, 16> CRC32_NIBBLE_TABLE = {
    0x00000000U,
    0x1DB71064U,
    0x3B6E20C8U,
    0x26D930ACU,
    0x76DC4190U,
    0x6B6B51F4U,
    0x4DB26158U,
    0x5005713CU,
    0xEDB88320U,
    0xF00F9344U,
    0xD6D6A3E8U,
    0xCB61B38CU,
    0x9B64C2B0U,
    0x86D3D2D4U,
    0xA00AE278U,
    0xBDBDF21CU,
};

[[nodiscard]] constexpr bool
    ranges_overlap(uint64_t a_first, uint64_t a_last, uint64_t b_first, uint64_t b_last) noexcept {
    return !(a_last < b_first || b_last < a_first);
}

[[nodiscard]] bool has_protective_mbr(const protective_mbr& mbr) noexcept {
    if(mbr.signature != MBR_SIGNATURE) {
        return false;
    }
    for(const mbr_partition_entry& entry: mbr.partitions) {
        if(entry.type == MBR_TYPE_PROTECTIVE_GPT && entry.first_lba == 1 &&
           entry.sector_count > 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] FixedString<36> decode_utf16le_name(const uint16_t (&raw)[36]) noexcept {
    FixedString<36> out{};
    for(uint16_t code_unit: raw) {
        if(code_unit == 0) {
            break;
        }
        const char ch = (code_unit <= 0x7FU && ascii::is_print(static_cast<char>(code_unit)))
                            ? static_cast<char>(code_unit)
                            : '?';
        (void)out.push_back(ch);
    }
    return out;
}

struct validated_header {
    gpt_header header{};
    uint64_t entries_bytes = 0;
    uint64_t entry_sectors = 0;
};

// Validate the primary GPT header at LBA 1. Mutates `sector` in place to zero
// the header CRC32 field while verifying the checksum, avoiding a second 4 KiB
// stack buffer.
[[nodiscard]] Result<validated_header> validate_primary_header(std::span<std::byte> sector,
                                                               uint32_t sector_size,
                                                               uint64_t total_blocks) noexcept {
    gpt_header hdr{};
    memcpy(&hdr, sector.data(), sizeof(hdr));
    if(hdr.signature != SIGNATURE || hdr.header_size < HEADER_SIZE ||
       hdr.header_size > sector_size || hdr.my_lba != 1) {
        return std::unexpected(uapi::err::INVAL);
    }

    memset(sector.data() + offsetof(gpt_header, header_crc32), 0, sizeof(hdr.header_crc32));
    if(crc32(sector.first(hdr.header_size)) != hdr.header_crc32) {
        return std::unexpected(uapi::err::INVAL);
    }

    if(hdr.alternate_lba <= 1 || hdr.alternate_lba >= total_blocks) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(hdr.first_usable_lba < 2 || hdr.last_usable_lba < hdr.first_usable_lba ||
       hdr.last_usable_lba >= total_blocks) {
        return std::unexpected(uapi::err::INVAL);
    }

    const uint32_t entry_size = hdr.size_of_partition_entry;
    const uint32_t entry_count = hdr.num_partition_entries;
    if(entry_count == 0 || entry_size < ENTRY_SIZE || entry_size > sector_size ||
       (entry_size & (entry_size - 1)) != 0) {
        return std::unexpected(uapi::err::INVAL);
    }

    const uint64_t entries_bytes = static_cast<uint64_t>(entry_count) * entry_size;
    const uint64_t entry_sectors = (entries_bytes + sector_size - 1) / sector_size;
    if(hdr.partition_entry_lba < 2 || hdr.partition_entry_lba >= total_blocks ||
       entry_sectors > total_blocks - hdr.partition_entry_lba ||
       hdr.partition_entry_lba + entry_sectors > hdr.first_usable_lba) {
        return std::unexpected(uapi::err::INVAL);
    }

    return validated_header{
        .header = hdr,
        .entries_bytes = entries_bytes,
        .entry_sectors = entry_sectors,
    };
}

}  // namespace

uint32_t crc32_update(uint32_t running, std::span<const std::byte> data) noexcept {
    uint32_t crc = ~running;
    for(std::byte raw: data) {
        const uint8_t b = std::to_integer<uint8_t>(raw);
        crc = (crc >> 4) ^ CRC32_NIBBLE_TABLE[(crc ^ b) & 0x0FU];
        crc = (crc >> 4) ^ CRC32_NIBBLE_TABLE[(crc ^ (b >> 4)) & 0x0FU];
    }
    return ~crc;
}

Result<table> parse(io::BlockDevice& disk) noexcept {
    const uint32_t sector_size = disk.block_size();
    const uint64_t total_blocks = disk.block_count();
    if(!is_supported_sector_size(sector_size) || total_blocks < 6) {
        return std::unexpected(uapi::err::INVAL);
    }

    // Single sector-sized stack buffer reused across MBR, header, and entries.
    std::array<std::byte, MAX_SECTOR_SIZE> sector_buf{};
    std::span<std::byte> sector{sector_buf.data(), sector_size};

    // 1. Validate protective MBR at LBA 0.
    SEELE_TRY_VOID(disk.read_blocks(0, sector));
    protective_mbr mbr{};
    memcpy(&mbr, sector.data(), sizeof(mbr));
    if(!has_protective_mbr(mbr)) {
        return std::unexpected(uapi::err::INVAL);
    }

    // 2. Read and validate primary GPT header at LBA 1.
    SEELE_TRY_VOID(disk.read_blocks(1, sector));
    const validated_header validated =
        SEELE_TRY(validate_primary_header(sector, sector_size, total_blocks));
    const gpt_header& hdr = validated.header;
    const uint32_t entry_size = hdr.size_of_partition_entry;
    const uint32_t entry_count = hdr.num_partition_entries;

    // 3. Stream partition entry array, verifying CRC32 and bounds/overlaps.
    table out{};
    out.disk_guid = hdr.disk_guid;
    out.first_usable_lba = hdr.first_usable_lba;
    out.last_usable_lba = hdr.last_usable_lba;

    uint32_t running_crc = 0;
    uint64_t bytes_remaining = validated.entries_bytes;
    uint32_t entry_index = 0;

    for(uint64_t s = 0; s < validated.entry_sectors; ++s) {
        SEELE_TRY_VOID(disk.read_blocks(hdr.partition_entry_lba + s, sector));
        const std::size_t chunk_bytes =
            static_cast<std::size_t>(std::min<uint64_t>(sector_size, bytes_remaining));
        running_crc = crc32_update(running_crc, sector.first(chunk_bytes));
        bytes_remaining -= chunk_bytes;

        for(std::size_t off = 0; off + entry_size <= chunk_bytes && entry_index < entry_count;
            off += entry_size, ++entry_index) {
            gpt_entry raw{};
            memcpy(&raw, sector.data() + off, sizeof(raw));
            if(is_zero(raw.type_guid)) {
                continue;
            }
            if(raw.starting_lba < hdr.first_usable_lba || raw.ending_lba > hdr.last_usable_lba ||
               raw.starting_lba > raw.ending_lba) {
                return std::unexpected(uapi::err::INVAL);
            }
            for(std::size_t prev = 0; prev < out.count; ++prev) {
                if(ranges_overlap(out.partitions[prev].first_lba,
                                  out.partitions[prev].last_lba,
                                  raw.starting_lba,
                                  raw.ending_lba)) {
                    return std::unexpected(uapi::err::INVAL);
                }
            }
            if(out.count >= MAX_PARTITIONS) {
                return std::unexpected(uapi::err::RANGE);
            }

            partition& dst = out.partitions[out.count++];
            dst.index = entry_index;
            dst.type_guid = raw.type_guid;
            dst.part_guid = raw.unique_guid;
            dst.first_lba = raw.starting_lba;
            dst.last_lba = raw.ending_lba;
            dst.attributes = raw.attributes;
            dst.name = decode_utf16le_name(raw.name);
        }
    }

    if(running_crc != hdr.partition_entry_array_crc32) {
        return std::unexpected(uapi::err::INVAL);
    }

    return out;
}

}  // namespace dev::gpt
