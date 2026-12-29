#include "dev/block_device.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "uapi/syscall.h"
#include "util/assert.h"
#include "util/fixed_string.h"
#include "util/format.h"
#include "util/result.h"

namespace dev {
namespace {

constexpr uint32_t MIN_BLOCK_SIZE = 512;

block_entry g_entries[MAX_BLOCK_DEVICES]{};
std::atomic<std::size_t> g_count{0};

[[nodiscard]] constexpr bool is_valid_block_size(uint32_t size) noexcept {
    // Avoid `std::has_single_bit`, which can lower to libgcc `__popcountdi2` at -O0.
    return size >= MIN_BLOCK_SIZE && (size & (size - 1)) == 0;
}

[[nodiscard]] FixedString<16> format_block_name(std::size_t index) noexcept {
    std::array<char, FixedString<16>::CAPACITY + 1> buf{};
    const std::size_t len = ::format_to(std::span<char>{buf}, "blk{}", index);
    SEELE_ASSERT(len <= FixedString<16>::CAPACITY,
                 "dev::attach: block device name exceeds capacity");
    return FixedString<16>{
        std::string_view{buf.data(), len}
    };
}

[[nodiscard]] Result<std::size_t> validate_range(const block_info& meta,
                                                 uint64_t lba,
                                                 std::size_t byte_len) noexcept {
    SEELE_ASSERT(is_valid_block_size(meta.block_size),
                 "dev::BlockDevice: invalid logical block_size");
    if(byte_len % meta.block_size != 0) {
        return std::unexpected(uapi::err::INVAL);
    }
    const uint64_t count = byte_len / meta.block_size;
    if(lba > meta.block_count || count > meta.block_count - lba) {
        return std::unexpected(uapi::err::INVAL);
    }
    return static_cast<std::size_t>(count);
}

}  // namespace

Result<void> BlockDevice::read_blocks(uint64_t lba, std::span<std::byte> out) noexcept {
    const std::size_t count = SEELE_TRY(validate_range(info(), lba, out.size()));
    if(count == 0) {
        return {};
    }
    return do_read_blocks(lba, out);
}

Result<void> BlockDevice::write_blocks(uint64_t lba, std::span<const std::byte> data) noexcept {
    const block_info& meta = info();
    const std::size_t count = SEELE_TRY(validate_range(meta, lba, data.size()));
    if(meta.read_only) {
        return std::unexpected(uapi::err::ROFS);
    }
    if(count == 0) {
        return {};
    }
    return do_write_blocks(lba, data);
}

Result<void> BlockDevice::flush() noexcept {
    const block_info& meta = info();
    SEELE_ASSERT(is_valid_block_size(meta.block_size),
                 "dev::BlockDevice: invalid logical block_size");
    if(!meta.supports_flush) {
        return {};
    }
    return do_flush();
}

PartitionBlockDevice::PartitionBlockDevice(BlockDevice& parent,
                                           uint64_t first_lba,
                                           uint64_t block_count,
                                           bool force_read_only) noexcept :
    m_parent(&parent), m_first_lba(first_lba),
    m_info{
        .block_size = parent.block_size(),
        .block_count = block_count,
        .read_only = parent.is_read_only() || force_read_only,
        .supports_flush = parent.supports_flush(),
    } {
    SEELE_ASSERT(block_count > 0 && first_lba <= parent.block_count() &&
                     block_count <= parent.block_count() - first_lba,
                 "PartitionBlockDevice: out-of-bounds subrange");
}

Result<PartitionBlockDevice> PartitionBlockDevice::make(BlockDevice& parent,
                                                        uint64_t first_lba,
                                                        uint64_t block_count,
                                                        bool force_read_only) noexcept {
    if(block_count == 0 || first_lba > parent.block_count() ||
       block_count > parent.block_count() - first_lba) {
        return std::unexpected(uapi::err::INVAL);
    }
    return PartitionBlockDevice{parent, first_lba, block_count, force_read_only};
}

Result<void> PartitionBlockDevice::do_read_blocks(uint64_t lba, std::span<std::byte> out) noexcept {
    return m_parent->read_blocks(m_first_lba + lba, out);
}

Result<void> PartitionBlockDevice::do_write_blocks(uint64_t lba,
                                                   std::span<const std::byte> data) noexcept {
    return m_parent->write_blocks(m_first_lba + lba, data);
}

Result<void> PartitionBlockDevice::do_flush() noexcept {
    return m_parent->flush();
}

std::optional<std::string_view> attach(BlockDevice& device) noexcept {
    const std::size_t index = g_count.load(std::memory_order_relaxed);
    if(index >= MAX_BLOCK_DEVICES) {
        return std::nullopt;
    }

    const block_info& meta = device.info();
    SEELE_ASSERT(is_valid_block_size(meta.block_size), "dev::attach: invalid logical block_size");

    g_entries[index].name = format_block_name(index);
    g_entries[index].device = &device;
    g_count.store(index + 1, std::memory_order_release);
    return g_entries[index].name.view();
}

std::span<const block_entry> block_devices() noexcept {
    const std::size_t count = g_count.load(std::memory_order_acquire);
    return std::span<const block_entry>{g_entries, count};
}

BlockDevice* block_device(std::size_t index) noexcept {
    const std::size_t count = g_count.load(std::memory_order_acquire);
    return index < count ? g_entries[index].device : nullptr;
}

BlockDevice* find_block(std::string_view name) noexcept {
    for(const block_entry& entry: block_devices()) {
        if(entry.name == name) {
            return entry.device;
        }
    }
    return nullptr;
}

#if defined(SEELE_HOST)
void reset_block_devices_for_test() noexcept {
    for(block_entry& entry: g_entries) {
        entry = block_entry{};
    }
    g_count.store(0, std::memory_order_release);
}
#endif

}  // namespace dev
