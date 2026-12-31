#pragma once

// Shared user-space helper mapping negative `uapi::err::*` return values to
// short human-readable messages for diagnostics.

#include <cstdint>
#include <string_view>

namespace user {

// Return a static English description of `err` (a negative `uapi::err::*`
// value); unknown values map to "unknown error".
[[nodiscard]] std::string_view err_text(int64_t err) noexcept;

}  // namespace user
