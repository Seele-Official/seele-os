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
// All fields are public structural values (no non-structural wrappers such as
// `std::string_view` or `std::span`) so `std::define_static_array` can promote
// the table to static storage and entries can be passed as template arguments.
struct syscall_desc {
    std::meta::info fn{};
    uint64_t number = 0;
    const char* name_data = nullptr;
    size_t name_len = 0;
    std::meta::info return_type{};
    std::meta::info param_types[MAX_SYSCALL_ARGS]{};
    size_t arity = 0;

    [[nodiscard]] consteval std::string_view name() const noexcept {
        return std::string_view{this->name_data, this->name_len};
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
    if(!std::meta::is_function(fn) || !std::meta::is_noexcept(fn)) {
        return false;
    }
    if(!is_reg_ret_type(std::meta::return_type_of(fn))) {
        return false;
    }
    const std::vector<std::meta::info> params = std::meta::parameters_of(fn);
    if(params.size() > MAX_SYSCALL_ARGS) {
        return false;
    }
    for(std::meta::info param: params) {
        if(!is_reg_arg_type(std::meta::type_of(param))) {
            return false;
        }
    }
    return true;
}

consteval std::vector<std::meta::info> collect_abi_functions() {
    std::vector<std::meta::info> fns;
    for(std::meta::info member:
        std::meta::members_of(^^uapi::abi, std::meta::access_context::current())) {
        if(std::meta::is_function(member)) {
            fns.push_back(member);
        }
    }
    return fns;
}

consteval bool all_abi_functions_annotated() {
    for(std::meta::info fn: collect_abi_functions()) {
        if(std::meta::annotations_of_with_type(fn, ^^syscall_nr).size() != 1) {
            return false;
        }
    }
    return true;
}

consteval bool all_abi_functions_valid() {
    for(std::meta::info fn: collect_abi_functions()) {
        if(!is_valid_syscall_abi(fn)) {
            return false;
        }
    }
    return true;
}

consteval std::vector<syscall_desc> build_syscall_table() {
    std::vector<syscall_desc> table;
    for(std::meta::info fn: collect_abi_functions()) {
        const auto anns = std::meta::annotations_of_with_type(fn, ^^syscall_nr);
        const uint64_t nr = std::meta::extract<syscall_nr>(anns[0]).value;
        const std::string_view id = std::meta::identifier_of(fn);
        const std::vector<std::meta::info> params = std::meta::parameters_of(fn);

        syscall_desc desc{};
        desc.fn = fn;
        desc.number = nr;
        desc.name_data = std::define_static_string(id);
        desc.name_len = id.size();
        desc.return_type = std::meta::return_type_of(fn);
        desc.arity = params.size();
        for(size_t i = 0; i < params.size(); ++i) {
            desc.param_types[i] = std::meta::type_of(params[i]);
        }
        table.push_back(desc);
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
    std::vector<uint64_t> defined;
    for(std::meta::info member:
        std::meta::members_of(^^uapi::sys, std::meta::access_context::current())) {
        if(std::meta::is_variable(member)) {
            defined.push_back(std::meta::extract<uint64_t>(member));
        }
    }
    for(size_t i = 0; i < defined.size(); ++i) {
        for(size_t j = i + 1; j < defined.size(); ++j) {
            if(defined[i] == defined[j]) {
                return false;
            }
        }
        bool found = false;
        for(const syscall_desc& entry: table) {
            if(entry.number == defined[i]) {
                found = true;
                break;
            }
        }
        if(!found) {
            return false;
        }
    }
    return true;
}

}  // namespace detail

static_assert(detail::all_abi_functions_annotated(),
              "uapi::abi: every function must carry exactly one uapi::syscall_nr annotation");
static_assert(
    detail::all_abi_functions_valid(),
    "uapi::abi: every syscall must be noexcept, take <= 6 register-width scalar/pointer args, and return void or a register-width scalar/pointer");

// Compile-time reflected syscall table built from `uapi::abi`.
inline constexpr std::span<const syscall_desc> SYSCALL_TABLE =
    std::define_static_array(detail::build_syscall_table());
inline constexpr size_t SYSCALL_COUNT = SYSCALL_TABLE.size();

static_assert(SYSCALL_COUNT > 0, "uapi::abi: no syscall declarations discovered");
static_assert(detail::has_unique_syscall_numbers(SYSCALL_TABLE),
              "uapi::abi: duplicate syscall number annotation");
static_assert(detail::covers_all_sys_constants(SYSCALL_TABLE),
              "uapi::sys: every syscall number constant must be declared in uapi::abi");

// Look up a syscall's reflected C symbol name (e.g. `"sys_read"`) by number,
// or `std::nullopt` when `number` is not registered in `uapi::abi`.
[[nodiscard]] constexpr std::optional<std::string_view> syscall_name(uint64_t number) noexcept {
    template for(constexpr syscall_desc entry: SYSCALL_TABLE) {
        if(number == entry.number) {
            return entry.name();
        }
    }
    return std::nullopt;
}

}  // namespace uapi
