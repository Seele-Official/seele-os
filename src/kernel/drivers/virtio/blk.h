#pragma once

// Modern VirtIO block device driver (`DeviceID == 2`).

#include "drivers/registry.h"
#include "drivers/virtio/mmio.h"
#include "platform/device.h"

namespace drivers::virtio::blk {

// Probe a modern VirtIO MMIO block device and construct a `VirtioBlk` instance
// in the driver private-state arena via `drivers::alloc_private`.
[[nodiscard]] drivers::probe_result probe(platform::Device& device,
                                          MmioTransport transport) noexcept;

}  // namespace drivers::virtio::blk
