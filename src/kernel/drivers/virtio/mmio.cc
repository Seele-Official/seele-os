#include "drivers/virtio/mmio.h"

#include <cstdint>
#include <optional>

#include "diag/console.h"
#include "drivers/registry.h"
#include "drivers/virtio/blk.h"
#include "drivers/virtio/virtqueue.h"
#include "platform/device.h"
#include "platform/mmio.h"

namespace drivers::virtio {
namespace {

constexpr const char* MATCH[] = {"virtio,mmio", nullptr};
constexpr uint64_t MIN_MMIO_SIZE = reg::CONFIG_BASE;

}  // namespace

void MmioTransport::reset() noexcept {
    m_region.write<uint32_t>(reg::STATUS, 0);
    m_region.fence();
}

uint32_t MmioTransport::status() const noexcept {
    return m_region.read<uint32_t>(reg::STATUS);
}

void MmioTransport::set_status(uint32_t bits) noexcept {
    m_region.fence();
    m_region.write<uint32_t>(reg::STATUS, bits);
    m_region.fence();
}

void MmioTransport::add_status(uint32_t bit) noexcept {
    set_status(status() | bit);
}

void MmioTransport::fail() noexcept {
    add_status(STATUS_FAILED);
}

uint64_t MmioTransport::read_device_features() noexcept {
    m_region.write<uint32_t>(reg::DEVICE_FEATURES_SEL, 0);
    m_region.fence();
    const uint64_t lo = m_region.read<uint32_t>(reg::DEVICE_FEATURES);
    m_region.write<uint32_t>(reg::DEVICE_FEATURES_SEL, 1);
    m_region.fence();
    const uint64_t hi = m_region.read<uint32_t>(reg::DEVICE_FEATURES);
    return lo | (hi << 32);
}

void MmioTransport::write_driver_features(uint64_t features) noexcept {
    m_region.write<uint32_t>(reg::DRIVER_FEATURES_SEL, 0);
    m_region.fence();
    m_region.write<uint32_t>(reg::DRIVER_FEATURES, static_cast<uint32_t>(features));
    m_region.write<uint32_t>(reg::DRIVER_FEATURES_SEL, 1);
    m_region.fence();
    m_region.write<uint32_t>(reg::DRIVER_FEATURES, static_cast<uint32_t>(features >> 32));
    m_region.fence();
}

std::optional<uint64_t> MmioTransport::negotiate_features(uint64_t supported) noexcept {
    const uint64_t offered = read_device_features();
    const uint64_t accepted = offered & (supported | VIRTIO_F_VERSION_1);
    if((accepted & VIRTIO_F_VERSION_1) == 0) {
        return std::nullopt;
    }

    write_driver_features(accepted);
    add_status(STATUS_FEATURES_OK);
    if((status() & STATUS_FEATURES_OK) == 0) {
        return std::nullopt;
    }
    return accepted;
}

uint32_t MmioTransport::queue_max_size(uint32_t queue) noexcept {
    m_region.write<uint32_t>(reg::QUEUE_SEL, queue);
    m_region.fence();
    return m_region.read<uint32_t>(reg::QUEUE_NUM_MAX);
}

bool MmioTransport::setup_queue(uint32_t queue, const SplitVirtqueue& vq) noexcept {
    m_region.write<uint32_t>(reg::QUEUE_SEL, queue);
    m_region.fence();
    if(m_region.read<uint32_t>(reg::QUEUE_READY) != 0) {
        return false;
    }

    const uint64_t desc_pa = vq.desc_phys();
    const uint64_t avail_pa = vq.avail_phys();
    const uint64_t used_pa = vq.used_phys();

    m_region.write<uint32_t>(reg::QUEUE_NUM, vq.size());
    m_region.write<uint32_t>(reg::QUEUE_DESC_LOW, static_cast<uint32_t>(desc_pa));
    m_region.write<uint32_t>(reg::QUEUE_DESC_HIGH, static_cast<uint32_t>(desc_pa >> 32));
    m_region.write<uint32_t>(reg::QUEUE_DRIVER_LOW, static_cast<uint32_t>(avail_pa));
    m_region.write<uint32_t>(reg::QUEUE_DRIVER_HIGH, static_cast<uint32_t>(avail_pa >> 32));
    m_region.write<uint32_t>(reg::QUEUE_DEVICE_LOW, static_cast<uint32_t>(used_pa));
    m_region.write<uint32_t>(reg::QUEUE_DEVICE_HIGH, static_cast<uint32_t>(used_pa >> 32));
    m_region.fence();
    m_region.write<uint32_t>(reg::QUEUE_READY, 1);
    m_region.fence();
    return true;
}

void MmioTransport::notify(uint32_t queue) noexcept {
    m_region.fence();
    m_region.write<uint32_t>(reg::QUEUE_NOTIFY, queue);
}

uint32_t MmioTransport::ack_interrupt() noexcept {
    const uint32_t isr = m_region.read<uint32_t>(reg::INTERRUPT_STATUS);
    if(isr != 0) {
        m_region.write<uint32_t>(reg::INTERRUPT_ACK, isr);
        m_region.fence();
    }
    return isr;
}

uint32_t MmioTransport::read_config_u32(uint64_t offset) const noexcept {
    return m_region.read<uint32_t>(reg::CONFIG_BASE + offset);
}

uint64_t MmioTransport::read_config_u64(uint64_t offset) const noexcept {
    // VirtIO 1.2 §2.5.1: retry multi-word config reads if ConfigGeneration changes.
    while(true) {
        const uint32_t gen_before = m_region.read<uint32_t>(reg::CONFIG_GENERATION);
        m_region.fence();
        const uint64_t lo = m_region.read<uint32_t>(reg::CONFIG_BASE + offset);
        const uint64_t hi = m_region.read<uint32_t>(reg::CONFIG_BASE + offset + 4);
        m_region.fence();
        const uint32_t gen_after = m_region.read<uint32_t>(reg::CONFIG_GENERATION);
        if(gen_before == gen_after) {
            return lo | (hi << 32);
        }
    }
}

namespace {

drivers::probe_result probe(platform::Device& device, void* priv) noexcept {
    (void)priv;
    const auto region = mmio::map(device);
    if(!region || region->size() < MIN_MMIO_SIZE) {
        return drivers::probe_result::failed();
    }

    const uint32_t magic = region->read<uint32_t>(reg::MAGIC_VALUE);
    const uint32_t version = region->read<uint32_t>(reg::VERSION);
    if(magic != MAGIC_VALUE || version != VERSION_MODERN) {
        LOG_WARN("virtio-mmio: {} unexpected magic={:#x} version={}",
                 device.name(),
                 magic,
                 version);
        return drivers::probe_result::failed();
    }

    const uint32_t device_id = region->read<uint32_t>(reg::DEVICE_ID);
    if(device_id == DEVICE_ID_NONE) {
        LOG_DEBUG("virtio-mmio: {} empty slot", device.name());
        return drivers::probe_result::absent();
    }

    MmioTransport transport{*region, device_id};
    switch(device_id) {
        case DEVICE_ID_BLOCK: return blk::probe(device, transport);
        default:
            LOG_DEBUG("virtio-mmio: {} unsupported device id {}", device.name(), device_id);
            return drivers::probe_result::absent();
    }
}

}  // namespace

constinit const drivers::descriptor VIRTIO_MMIO_DRIVER{
    .name = "virtio-mmio",
    .match = MATCH,
    .level = drivers::InitLevel::Device,
    .priority = 0,
    .priv_size = 0,
    .probe = probe,
};

}  // namespace drivers::virtio
