#pragma once

// Reflection-generated lookup table mapping negative `uapi::err::*` error codes
// to their C++ identifier names (e.g. `uapi::err::INVAL` -> `"INVAL"`).
//
// Built at compile time directly from `namespace uapi::err` so adding or
// renaming error constants in `libs/uapi/syscall.h` stays in sync automatically.

#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "uapi/syscall.h"

namespace uapi {

namespace err_detail {

struct err_entry {
    const char* name = nullptr;
    size_t len = 0;
    int64_t code = 0;
};

consteval std::vector<err_entry> build_err_table() {
    std::vector<err_entry> table;
    for(std::meta::info member:
        std::meta::members_of(^^uapi::err, std::meta::access_context::current())) {
        if(!std::meta::is_variable(member)) {
            continue;
        }
        if(!std::meta::is_same_type(std::meta::remove_cv(std::meta::type_of(member)), ^^int64_t)) {
            continue;
        }
        const int64_t code = std::meta::extract<int64_t>(member);
        const std::string_view id = std::meta::identifier_of(member);
        table.push_back(err_entry{
            .name = std::define_static_string(id),
            .len = id.size(),
            .code = code,
        });
    }
    return table;
}

consteval bool has_unique_err_codes(std::span<const err_entry> table) noexcept {
    for(size_t i = 0; i < table.size(); ++i) {
        for(size_t j = i + 1; j < table.size(); ++j) {
            if(table[i].code == table[j].code) {
                return false;
            }
        }
    }
    return true;
}

inline constexpr std::span<const err_entry> ERR_TABLE = std::define_static_array(build_err_table());

static_assert(!ERR_TABLE.empty(), "uapi::err: expected at least one int64_t error constant");
static_assert(has_unique_err_codes(ERR_TABLE), "uapi::err: duplicate error code values");

}  // namespace err_detail

// Return the reflected name of a `uapi::err::*` error code (e.g. `"INVAL"`),
// or `std::nullopt` when `code` does not match any declared constant.
[[nodiscard]] constexpr std::optional<std::string_view> err_name(int64_t code) noexcept {
    for(const err_detail::err_entry& entry: err_detail::ERR_TABLE) {
        if(entry.code == code) {
            return std::string_view{entry.name, entry.len};
        }
    }
    return std::nullopt;
}

static_assert(err_name(err::INVAL) == std::string_view{"INVAL"});
static_assert(err_name(err::NOENT) == std::string_view{"NOENT"});
static_assert(err_name(0) == std::nullopt);

}  // namespace uapi
