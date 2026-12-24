#pragma once

// Modern VirtIO MMIO (version 2) transport wrapper and driver descriptor.
//
// `VIRTIO_MMIO_DRIVER` matches all `"virtio,mmio"` nodes and dispatches by
// `DeviceID` to concrete VirtIO device drivers (currently virtio-blk, id 2).

#include <cstdint>
#include <optional>

#include "drivers/registry.h"
#include "drivers/virtio/virtqueue.h"
#include "platform/mmio.h"

namespace drivers::virtio {

// Common VirtIO 1.2 feature bits.
inline constexpr uint64_t VIRTIO_F_VERSION_1 = uint64_t{1} << 32;

// VirtIO device IDs (VirtIO 1.2 §5).
inline constexpr uint32_t DEVICE_ID_NONE = 0;
inline constexpr uint32_t DEVICE_ID_BLOCK = 2;

// VirtIO device status bits (VirtIO 1.2 §2.1).
inline constexpr uint32_t STATUS_ACKNOWLEDGE = 1u << 0;
inline constexpr uint32_t STATUS_DRIVER = 1u << 1;
inline constexpr uint32_t STATUS_DRIVER_OK = 1u << 2;
inline constexpr uint32_t STATUS_FEATURES_OK = 1u << 3;
inline constexpr uint32_t STATUS_FAILED = 1u << 7;

// VirtIO MMIO v2 register offsets (VirtIO 1.2 §4.2.2).
namespace reg {

inline constexpr uint64_t MAGIC_VALUE = 0x000;
inline constexpr uint64_t VERSION = 0x004;
inline constexpr uint64_t DEVICE_ID = 0x008;
inline constexpr uint64_t VENDOR_ID = 0x00c;
inline constexpr uint64_t DEVICE_FEATURES = 0x010;
inline constexpr uint64_t DEVICE_FEATURES_SEL = 0x014;
inline constexpr uint64_t DRIVER_FEATURES = 0x020;
inline constexpr uint64_t DRIVER_FEATURES_SEL = 0x024;
inline constexpr uint64_t QUEUE_SEL = 0x030;
inline constexpr uint64_t QUEUE_NUM_MAX = 0x034;
inline constexpr uint64_t QUEUE_NUM = 0x038;
inline constexpr uint64_t QUEUE_READY = 0x044;
inline constexpr uint64_t QUEUE_NOTIFY = 0x050;
inline constexpr uint64_t INTERRUPT_STATUS = 0x060;
inline constexpr uint64_t INTERRUPT_ACK = 0x064;
inline constexpr uint64_t STATUS = 0x070;
inline constexpr uint64_t QUEUE_DESC_LOW = 0x080;
inline constexpr uint64_t QUEUE_DESC_HIGH = 0x084;
inline constexpr uint64_t QUEUE_DRIVER_LOW = 0x090;
inline constexpr uint64_t QUEUE_DRIVER_HIGH = 0x094;
inline constexpr uint64_t QUEUE_DEVICE_LOW = 0x0a0;
inline constexpr uint64_t QUEUE_DEVICE_HIGH = 0x0a4;
inline constexpr uint64_t CONFIG_GENERATION = 0x0fc;
inline constexpr uint64_t CONFIG_BASE = 0x100;

}  // namespace reg

inline constexpr uint32_t MAGIC_VALUE = 0x74726976u;  // "virt" in little-endian
inline constexpr uint32_t VERSION_MODERN = 2u;

class MmioTransport {
public:
    constexpr MmioTransport() noexcept = default;

    constexpr MmioTransport(mmio::Region region, uint32_t device_id) noexcept :
        m_region(region), m_device_id(device_id) {}

    [[nodiscard]] uint32_t device_id() const noexcept {
        return m_device_id;
    }

    [[nodiscard]] uint64_t config_size() const noexcept {
        return m_region.size() > reg::CONFIG_BASE ? m_region.size() - reg::CONFIG_BASE : 0;
    }

    void reset() noexcept;

    [[nodiscard]] uint32_t status() const noexcept;
    void set_status(uint32_t bits) noexcept;
    void add_status(uint32_t bit) noexcept;
    void fail() noexcept;

    [[nodiscard]] uint64_t read_device_features() noexcept;
    void write_driver_features(uint64_t features) noexcept;

    // Intersect device features with `supported` (always requiring
    // `VIRTIO_F_VERSION_1`), write the accepted set, set `FEATURES_OK`, and
    // verify the device kept `FEATURES_OK`. Returns std::nullopt on rejection.
    [[nodiscard]] std::optional<uint64_t> negotiate_features(uint64_t supported) noexcept;

    [[nodiscard]] uint32_t queue_max_size(uint32_t queue) noexcept;
    [[nodiscard]] bool setup_queue(uint32_t queue, const SplitVirtqueue& vq) noexcept;

    void notify(uint32_t queue) noexcept;
    [[nodiscard]] uint32_t ack_interrupt() noexcept;

    [[nodiscard]] uint32_t read_config_u32(uint64_t offset) const noexcept;
    [[nodiscard]] uint64_t read_config_u64(uint64_t offset) const noexcept;

private:
    mmio::Region m_region{};
    uint32_t m_device_id = DEVICE_ID_NONE;
};

extern const drivers::descriptor VIRTIO_MMIO_DRIVER;

}  // namespace drivers::virtio
