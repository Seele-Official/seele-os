#pragma once

// Hardware-independent block-device interface and partition slice wrapper.
//
// `io::BlockDevice` exposes synchronous, block-aligned LBA I/O for schedulable
// thread contexts (no early-boot or panic polling path). It depends only on
// freestanding headers and shared utilities so higher layers (GPT, FatFs, host
// tools, and host tests) can exercise it against an in-memory or file-backed
// implementation.

#include <cstddef>
#include <cstdint>
#include <span>

#include "util/result.h"

namespace io {

inline constexpr uint32_t MIN_BLOCK_SIZE = 512;

[[nodiscard]] constexpr bool is_valid_block_size(uint32_t size) noexcept {
    // Avoid `std::has_single_bit`, which can lower to libgcc `__popcountdi2` at -O0.
    return size >= MIN_BLOCK_SIZE && (size & (size - 1)) == 0;
}

// Immutable geometry and capability snapshot of a block device.
struct block_info {
    uint32_t block_size = 0;   // power-of-two logical block size in bytes (>= 512)
    uint64_t block_count = 0;  // total logical blocks addressable as [0, block_count)
    bool read_only = false;
    bool supports_flush = false;
};

// Non-owning block-device interface using NVI to enforce uniform argument checks.
//
// Validation order for `read_blocks()` / `write_blocks()`:
//   1. Assert `block_size` is a power of two >= 512.
//   2. Return `uapi::err::INVAL` if buffer size is not a multiple of `block_size`.
//   3. Return `uapi::err::INVAL` if `[lba, lba + count)` overflows or exceeds `block_count`.
//   4. For `write_blocks()`, return `uapi::err::ROFS` if `read_only` is true.
//   5. Return success immediately without calling the backend if buffer is empty.
//   6. Delegate to `do_read_blocks()` / `do_write_blocks()`.
//
// On backend error (`uapi::err::IO`), a multi-request transfer may have
// partially read or written earlier blocks.
//
// Kernel backend precondition: current thread is non-idle, interrupts enabled
// (SIE = 1), and no spinlock held.
class BlockDevice {
public:
    [[nodiscard]] virtual const block_info& info() const noexcept = 0;

    [[nodiscard]] uint32_t block_size() const noexcept {
        return info().block_size;
    }

    [[nodiscard]] uint64_t block_count() const noexcept {
        return info().block_count;
    }

    [[nodiscard]] uint64_t total_bytes() const noexcept {
        return block_count() * block_size();
    }

    [[nodiscard]] bool is_read_only() const noexcept {
        return info().read_only;
    }

    [[nodiscard]] bool supports_flush() const noexcept {
        return info().supports_flush;
    }

    // Read `out.size() / block_size()` logical blocks starting at `lba`.
    [[nodiscard]] Result<void> read_blocks(uint64_t lba, std::span<std::byte> out) noexcept;

    // Write `data.size() / block_size()` logical blocks starting at `lba`.
    [[nodiscard]] Result<void> write_blocks(uint64_t lba, std::span<const std::byte> data) noexcept;

    // Flush volatile write caches to persistent storage. Returns success without
    // calling `do_flush()` when `supports_flush()` is false.
    [[nodiscard]] Result<void> flush() noexcept;

protected:
    // Devices live in static storage or the driver arena and are never freed.
    ~BlockDevice() = default;

    // Backend hooks invoked only after NVI validation passes and with a
    // non-empty, block-aligned, in-bounds range (and writable device for writes).
    [[nodiscard]] virtual Result<void> do_read_blocks(uint64_t lba,
                                                      std::span<std::byte> out) noexcept = 0;
    [[nodiscard]] virtual Result<void>
        do_write_blocks(uint64_t lba, std::span<const std::byte> data) noexcept = 0;
    [[nodiscard]] virtual Result<void> do_flush() noexcept = 0;
};

// Non-owning `BlockDevice` view over a contiguous LBA subrange
// `[first_lba, first_lba + block_count)` of a parent `BlockDevice`.
//
// The caller must keep `parent` alive for the lifetime of this slice.
class PartitionBlockDevice final : public BlockDevice {
public:
    // Construct a validated slice. Precondition: `block_count > 0` and
    // `[first_lba, first_lba + block_count)` lies within `parent.block_count()`.
    PartitionBlockDevice(BlockDevice& parent,
                         uint64_t first_lba,
                         uint64_t block_count,
                         bool force_read_only = false) noexcept;

    PartitionBlockDevice(const PartitionBlockDevice&) noexcept = default;
    PartitionBlockDevice& operator= (const PartitionBlockDevice&) noexcept = default;
    PartitionBlockDevice(PartitionBlockDevice&&) noexcept = default;
    PartitionBlockDevice& operator= (PartitionBlockDevice&&) noexcept = default;
    ~PartitionBlockDevice() noexcept = default;

    // Checked factory returning `uapi::err::INVAL` if `block_count == 0` or the
    // subrange exceeds `parent.block_count()`.
    [[nodiscard]] static Result<PartitionBlockDevice> make(BlockDevice& parent,
                                                           uint64_t first_lba,
                                                           uint64_t block_count,
                                                           bool force_read_only = false) noexcept;

    [[nodiscard]] const block_info& info() const noexcept override {
        return m_info;
    }

    [[nodiscard]] uint64_t first_lba() const noexcept {
        return m_first_lba;
    }

    [[nodiscard]] BlockDevice& parent() const noexcept {
        return *m_parent;
    }

protected:
    [[nodiscard]] Result<void> do_read_blocks(uint64_t lba,
                                              std::span<std::byte> out) noexcept override;
    [[nodiscard]] Result<void> do_write_blocks(uint64_t lba,
                                               std::span<const std::byte> data) noexcept override;
    [[nodiscard]] Result<void> do_flush() noexcept override;

private:
    BlockDevice* m_parent = nullptr;
    uint64_t m_first_lba = 0;
    block_info m_info{};
};

}  // namespace io
