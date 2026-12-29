#pragma once

// Block-device interface and fixed-capacity block-device registry.
//
// `dev::BlockDevice` exposes synchronous, block-aligned LBA I/O for schedulable
// thread contexts (no early-boot or panic polling path). It depends only on
// freestanding headers and shared utilities so higher layers (cache, disk
// filesystems) can be exercised on the host test suite with an in-memory fake.
//
// Backends live in static storage or the driver arena and are never freed; the
// registry below borrows each probed object pointer for the rest of the kernel.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "util/fixed_string.h"
#include "util/result.h"

namespace dev {

#ifndef SEELE_MAX_BLOCK_DEVICES
#error "SEELE_MAX_BLOCK_DEVICES is not defined: build through CMake (see CMakeLists.txt)"
#endif
constexpr std::size_t MAX_BLOCK_DEVICES = SEELE_MAX_BLOCK_DEVICES;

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

struct block_entry {
    FixedString<16> name{};
    BlockDevice* device = nullptr;
};

// Register `device` with the next sequential bus-agnostic name (`blk0`, `blk1`,
// ...). Returns the assigned name view, or std::nullopt if the fixed-capacity
// table is full. Intended for single-threaded boot probe before publication to
// other harts.
[[nodiscard]] std::optional<std::string_view> attach(BlockDevice& device) noexcept;

// Snapshot span of all registered block devices in attachment order.
[[nodiscard]] std::span<const block_entry> block_devices() noexcept;

// Return the `index`-th registered block device, or nullptr if out of range.
[[nodiscard]] BlockDevice* block_device(std::size_t index) noexcept;

// Find a registered block device by assigned name (e.g. "blk0"), or nullptr.
[[nodiscard]] BlockDevice* find_block(std::string_view name) noexcept;

#if defined(SEELE_HOST)
// Clear the static block-device registry between host unit tests.
void reset_block_devices_for_test() noexcept;
#endif

}  // namespace dev
