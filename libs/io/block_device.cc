#include "io/block_device.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

#include "uapi/syscall.h"
#include "util/assert.h"
#include "util/result.h"

namespace io {
namespace {

[[nodiscard]] Result<std::size_t> validate_range(const block_info& meta,
                                                 uint64_t lba,
                                                 std::size_t byte_len) noexcept {
    SEELE_ASSERT(is_valid_block_size(meta.block_size),
                 "io::BlockDevice: invalid logical block_size");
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
                 "io::BlockDevice: invalid logical block_size");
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

}  // namespace io
