#pragma once

// Active interactive console character-device binding for the kernel.
//
// Backends live in static storage or the driver arena and are never freed; the
// binding below borrows the probed `io::CharDevice` pointer for the rest of
// the kernel.

#include "io/char_device.h"

namespace dev {

// Bind `device` as the active interactive console character device mounted on
// `/dev/console`. Called by the driver core when a probed object exposes
// `io::CharDevice`.
void attach(io::CharDevice& device) noexcept;

// Borrow the active interactive character device, or nullptr if none is bound.
[[nodiscard]] io::CharDevice* active_char() noexcept;

}  // namespace dev
