#include "dev/char_registry.h"

#include <atomic>

namespace {

// Borrowed pointer to the active interactive character device (driver-arena or
// static storage, never freed). Published during boot probe on the boot hart.
std::atomic<io::CharDevice*> g_active{nullptr};

}  // namespace

namespace dev {

void attach(io::CharDevice& device) noexcept {
    g_active.store(&device, std::memory_order_release);
}

io::CharDevice* active_char() noexcept {
    return g_active.load(std::memory_order_acquire);
}

}  // namespace dev
