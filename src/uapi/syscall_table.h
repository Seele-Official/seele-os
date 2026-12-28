#pragma once

// Reflection-generated syscall table built directly from the
// `[[= uapi::syscall_nr{...}]]`-annotated declarations in `uapi::abi`
// (`src/uapi/syscall_decl.h`) and validated against `uapi::sys`
// (`src/uapi/syscall.h`).
//
// All ABI inspection, validation, and metadata extraction use C++26 reflection
// (`<meta>`) directly without template traits or hand-maintained tables:
//   - `src/kernel/syscall/dispatch.cc` dispatches `frame->a7` and unpacks `a0..a5`
//     by splicing each entry's reflected parameter types and function.
//   - `src/user/crt/syscall.cc` emits the matching RV64 U-mode `ecall` stubs.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"

namespace uapi {

// Maximum number of RV64 register arguments (`a0..a5`) in the syscall ABI.
inline constexpr size_t MAX_SYSCALL_ARGS = 6;

// True when `type` is a `uapi::UserPtr<T>` specialization (kernel builds only).
consteval bool is_user_ptr_type(std::meta::info type) {
#ifdef SEELE_KERNEL
    const std::meta::info base = std::meta::remove_cv(type);
    return std::meta::has_template_arguments(base) && std::meta::template_of(base) == ^^UserPtr;
#else
    (void)type;
    return false;
#endif
}

// Structural reflected metadata for one syscall declaration in `uapi::abi`.
struct syscall_desc {
    std::meta::info fn{};
    uint64_t number = 0;

    [[nodiscard]] consteval std::string_view name() const noexcept {
        return std::meta::identifier_of(this->fn);
    }
};

namespace detail {

// A valid syscall register argument fits in one RV64 general-purpose register
// (`a0..a5`) with no floating-point or aggregate ABI conventions. `bool` is
// excluded to keep wire representations explicit integers.
consteval bool is_reg_arg_type(std::meta::info type) {
    const std::meta::info base = std::meta::remove_cv(type);
    if(base == ^^bool) {
        return false;
    }
    const bool scalar_or_ptr = std::meta::is_integral_type(base) || std::meta::is_enum_type(base) ||
                               std::meta::is_pointer_type(base) || is_user_ptr_type(base);
    return scalar_or_ptr && std::meta::size_of(base) <= sizeof(uint64_t);
}

consteval bool is_reg_ret_type(std::meta::info type) {
    return std::meta::is_void_type(type) || is_reg_arg_type(type);
}

consteval bool is_valid_syscall_abi(std::meta::info fn) {
    if(!std::meta::is_noexcept(fn) || !is_reg_ret_type(std::meta::return_type_of(fn))) {
        return false;
    }
    const auto params = std::meta::parameters_of(fn);
    return params.size() <= MAX_SYSCALL_ARGS && std::ranges::all_of(params, [](std::meta::info p) {
               return is_reg_arg_type(std::meta::type_of(p));
           });
}

consteval std::vector<syscall_desc> build_syscall_table() {
    std::vector<syscall_desc> table;
    for(std::meta::info fn:
        std::meta::members_of(^^uapi::abi, std::meta::access_context::current())) {
        if(!std::meta::is_function(fn)) {
            continue;
        }
        const auto anns = std::meta::annotations_of_with_type(fn, ^^syscall_nr);
        if(anns.size() != 1 || !is_valid_syscall_abi(fn)) {
            return {};
        }
        const uint64_t nr = std::meta::extract<syscall_nr>(anns[0]).value;
        table.push_back(syscall_desc{.fn = fn, .number = nr});
    }
    return table;
}

consteval bool has_unique_syscall_numbers(std::span<const syscall_desc> table) {
    for(size_t i = 0; i < table.size(); ++i) {
        for(size_t j = i + 1; j < table.size(); ++j) {
            if(table[i].number == table[j].number) {
                return false;
            }
        }
    }
    return true;
}

consteval bool covers_all_sys_constants(std::span<const syscall_desc> table) {
    std::vector<uint64_t> seen;
    for(std::meta::info member:
        std::meta::members_of(^^uapi::sys, std::meta::access_context::current())) {
        if(!std::meta::is_variable(member)) {
            continue;
        }
        const uint64_t val = std::meta::extract<uint64_t>(member);
        if(std::ranges::contains(seen, val) ||
           !std::ranges::any_of(table, [val](const syscall_desc& e) { return e.number == val; })) {
            return false;
        }
        seen.push_back(val);
    }
    return true;
}

}  // namespace detail

// Compile-time reflected syscall table built from `uapi::abi`.
inline constexpr std::span<const syscall_desc> SYSCALL_TABLE =
    std::define_static_array(detail::build_syscall_table());
inline constexpr size_t SYSCALL_COUNT = SYSCALL_TABLE.size();

static_assert(
    SYSCALL_COUNT > 0,
    "uapi::abi: every function must have one uapi::syscall_nr annotation, be noexcept, take <= 6 register-width scalar/pointer args, and return void or a register-width scalar/pointer");
static_assert(detail::has_unique_syscall_numbers(SYSCALL_TABLE),
              "uapi::abi: duplicate syscall number annotation");
static_assert(detail::covers_all_sys_constants(SYSCALL_TABLE),
              "uapi::sys: every syscall number constant must be declared in uapi::abi");

// Look up a syscall's reflected C symbol name (e.g. `"sys_read"`) by number,
// or `std::nullopt` when `number` is not registered in `uapi::abi`.
[[nodiscard]] constexpr std::optional<std::string_view> syscall_name(uint64_t number) noexcept {
    template for(constexpr syscall_desc entry: SYSCALL_TABLE) {
        if(number == entry.number) {
            constexpr std::string_view sym = entry.name();
            return std::string_view{std::define_static_string(sym), sym.size()};
        }
    }
    return std::nullopt;
}

}  // namespace uapi
