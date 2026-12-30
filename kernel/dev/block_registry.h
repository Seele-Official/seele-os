#pragma once

// Fixed-capacity block-device registry and kernel-global attachment API.
//
// `dev::BlockRegistry<Capacity>` is a self-contained, zero-global-state table
// mapping sequential bus-agnostic names (`blk0`, `blk1`, ...) to borrowed
// `io::BlockDevice*` pointers. The kernel instantiates one global registry in
// `dev/block_registry.cc` sized by `SEELE_MAX_BLOCK_DEVICES`, while host unit
// tests can instantiate `dev::BlockRegistry<N>` directly on the stack.

#include <array>
#include <atomic>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>

#include "io/block_device.h"
#include "util/assert.h"
#include "util/fixed_string.h"
#include "util/format.h"

namespace dev {

struct block_entry {
    FixedString<16> name{};
    io::BlockDevice* device = nullptr;
};

template <std::size_t Capacity>
class BlockRegistry {
public:
    static_assert(Capacity > 0, "BlockRegistry capacity must be positive");
    static constexpr std::size_t CAPACITY = Capacity;

    constexpr BlockRegistry() noexcept = default;
    ~BlockRegistry() noexcept = default;

    BlockRegistry(const BlockRegistry&) = delete;
    BlockRegistry& operator= (const BlockRegistry&) = delete;
    BlockRegistry(BlockRegistry&&) = delete;
    BlockRegistry& operator= (BlockRegistry&&) = delete;

    // Register `device` with the next sequential bus-agnostic name (`blk0`,
    // `blk1`, ...). Returns the assigned name view, or std::nullopt if the
    // table is full. Intended for single-threaded probe before publication.
    [[nodiscard]] std::optional<std::string_view> attach(io::BlockDevice& device) noexcept {
        const std::size_t index = m_count.load(std::memory_order_relaxed);
        if(index >= Capacity) {
            return std::nullopt;
        }

        const io::block_info& meta = device.info();
        SEELE_ASSERT(io::is_valid_block_size(meta.block_size),
                     "dev::BlockRegistry::attach: invalid logical block_size");

        m_entries[index].name = format_block_name(index);
        m_entries[index].device = &device;
        m_count.store(index + 1, std::memory_order_release);
        return m_entries[index].name.view();
    }

    // Snapshot span of all registered block devices in attachment order.
    [[nodiscard]] std::span<const block_entry> devices() const noexcept {
        const std::size_t count = m_count.load(std::memory_order_acquire);
        return std::span<const block_entry>{m_entries.data(), count};
    }

    // Return the `index`-th registered block device, or nullptr if out of range.
    [[nodiscard]] io::BlockDevice* at(std::size_t index) const noexcept {
        const std::size_t count = m_count.load(std::memory_order_acquire);
        return index < count ? m_entries[index].device : nullptr;
    }

    // Find a registered block device by assigned name (e.g. "blk0"), or nullptr.
    [[nodiscard]] io::BlockDevice* find(std::string_view name) const noexcept {
        for(const block_entry& entry: devices()) {
            if(entry.name == name) {
                return entry.device;
            }
        }
        return nullptr;
    }

private:
    [[nodiscard]] static FixedString<16> format_block_name(std::size_t index) noexcept {
        std::array<char, FixedString<16>::CAPACITY + 1> buf{};
        const std::size_t len = ::format_to(std::span<char>{buf}, "blk{}", index);
        SEELE_ASSERT(len <= FixedString<16>::CAPACITY,
                     "dev::BlockRegistry::attach: block device name exceeds capacity");
        return FixedString<16>{
            std::string_view{buf.data(), len}
        };
    }

    std::array<block_entry, Capacity> m_entries{};
    std::atomic<std::size_t> m_count{0};
};

// Register `device` in the kernel's global block-device registry.
[[nodiscard]] std::optional<std::string_view> attach(io::BlockDevice& device) noexcept;

// Snapshot span of all kernel-registered block devices in attachment order.
[[nodiscard]] std::span<const block_entry> block_devices() noexcept;

// Return the `index`-th kernel-registered block device, or nullptr if out of range.
[[nodiscard]] io::BlockDevice* block_device(std::size_t index) noexcept;

// Find a kernel-registered block device by assigned name (e.g. "blk0"), or nullptr.
[[nodiscard]] io::BlockDevice* find_block(std::string_view name) noexcept;

}  // namespace dev
