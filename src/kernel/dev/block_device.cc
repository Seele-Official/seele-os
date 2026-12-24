#include "dev/block_device.h"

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
#include "util/result.h"

namespace dev {
namespace {

constexpr uint32_t MIN_BLOCK_SIZE = 512;

block_entry g_entries[MAX_BLOCK_DEVICES]{};
std::atomic<std::size_t> g_count{0};

[[nodiscard]] constexpr bool is_valid_block_size(uint32_t size) noexcept {
    return size >= MIN_BLOCK_SIZE && (size & (size - 1)) == 0;
}

[[nodiscard]] FixedString<16> format_block_name(std::size_t index) noexcept {
    FixedString<16> name{"blk"};
    char digits[20]{};
    std::size_t len = 0;
    do {
        digits[len++] = static_cast<char>('0' + (index % 10));
        index /= 10;
    } while(index != 0);
    while(len > 0) {
        const bool ok = name.push_back(digits[--len]);
        SEELE_ASSERT(ok, "dev::attach: block device name exceeds capacity");
    }
    return name;
}

[[nodiscard]] Result<std::size_t> validate_io(const block_info& info,
                                              uint64_t lba,
                                              std::size_t byte_len,
                                              bool is_write) noexcept {
    SEELE_ASSERT(is_valid_block_size(info.block_size),
                 "dev::BlockDevice: invalid logical block_size");
    if(byte_len % info.block_size != 0) {
        return std::unexpected(uapi::err::INVAL);
    }
    const uint64_t count = byte_len / info.block_size;
    if(lba > info.block_count || count > info.block_count - lba) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(is_write && info.read_only) {
        return std::unexpected(uapi::err::ROFS);
    }
    return static_cast<std::size_t>(count);
}

}  // namespace

Result<void> BlockDevice::read_blocks(uint64_t lba, std::span<std::byte> out) noexcept {
    const std::size_t count = SEELE_TRY(validate_io(info(), lba, out.size(), false));
    if(count == 0) {
        return {};
    }
    return do_read_blocks(lba, out);
}

Result<void> BlockDevice::write_blocks(uint64_t lba, std::span<const std::byte> data) noexcept {
    const std::size_t count = SEELE_TRY(validate_io(info(), lba, data.size(), true));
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
