#include "dev/block_registry.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include "io/block_device.h"

namespace dev {
namespace {

#ifndef SEELE_MAX_BLOCK_DEVICES
#error "SEELE_MAX_BLOCK_DEVICES is not defined: build through CMake (see CMakeLists.txt)"
#endif

BlockRegistry<SEELE_MAX_BLOCK_DEVICES> g_registry{};

static_assert(std::is_trivially_destructible_v<decltype(g_registry)>,
              "global BlockRegistry must be trivially destructible");

}  // namespace

std::optional<std::string_view> attach(io::BlockDevice& device) noexcept {
    return g_registry.attach(device);
}

std::span<const block_entry> block_devices() noexcept {
    return g_registry.devices();
}

io::BlockDevice* block_device(std::size_t index) noexcept {
    return g_registry.at(index);
}

io::BlockDevice* find_block(std::string_view name) noexcept {
    return g_registry.find(name);
}

}  // namespace dev
