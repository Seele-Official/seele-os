#pragma once

// Reflection-generated SBI call table built from `[[= sbi::call_id{...}]]`
// declarations in `sbi::abi` (`arch/sbi/decl.h`) and validated against
// `sbi::eid` (`arch/sbi/types.h`).
//
// Host-testable: uses C++26 reflection (`<meta>`) with no inline assembly.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "arch/sbi/decl.h"
#include "arch/sbi/types.h"

namespace sbi {

// Maximum number of RV64 register arguments (`a0..a5`) in the SBI ABI.
inline constexpr size_t MAX_SBI_ARGS = 6;

// Structural reflected metadata for one SBI declaration in `sbi::abi`.
struct call_desc {
    std::meta::info fn{};
    uint64_t eid = 0;
    uint64_t fid = 0;

    [[nodiscard]] consteval std::string_view name() const noexcept {
        return std::meta::identifier_of(this->fn);
    }
};

namespace detail {

// Valid SBI register arguments are non-`bool` scalar or enum values (such as
// `Paddr`) fitting in one RV64 GPR (`a0..a5`). Raw pointers are excluded.
consteval bool is_reg_arg_type(std::meta::info type) {
    const std::meta::info base = std::meta::remove_cv(type);
    if(base == ^^bool) {
        return false;
    }
    return (std::meta::is_integral_type(base) || std::meta::is_enum_type(base)) &&
           std::meta::size_of(base) <= sizeof(uint64_t);
}

consteval bool is_valid_sbi_abi(std::meta::info fn) {
    if(!std::meta::is_noexcept(fn) ||
       std::meta::remove_cv(std::meta::return_type_of(fn)) != ^^Ret) {
        return false;
    }
    const auto params = std::meta::parameters_of(fn);
    return params.size() <= MAX_SBI_ARGS && std::ranges::all_of(params, [](std::meta::info p) {
               return is_reg_arg_type(std::meta::type_of(p));
           });
}

consteval std::vector<call_desc> build_sbi_table() {
    std::vector<call_desc> table;
    for(std::meta::info fn:
        std::meta::members_of(^^sbi::abi, std::meta::access_context::current())) {
        if(!std::meta::is_function(fn)) {
            continue;
        }
        const auto anns = std::meta::annotations_of_with_type(fn, ^^call_id);
        if(anns.size() != 1 || !is_valid_sbi_abi(fn)) {
            return {};
        }
        const call_id id = std::meta::extract<call_id>(anns[0]);
        table.push_back(call_desc{.fn = fn, .eid = id.eid, .fid = id.fid});
    }
    return table;
}

consteval bool has_unique_call_ids(std::span<const call_desc> table) {
    for(size_t i = 0; i < table.size(); ++i) {
        for(size_t j = i + 1; j < table.size(); ++j) {
            if(table[i].eid == table[j].eid && table[i].fid == table[j].fid) {
                return false;
            }
        }
    }
    return true;
}

consteval bool covers_all_eid_constants(std::span<const call_desc> table) {
    std::vector<uint64_t> seen;
    for(std::meta::info member:
        std::meta::members_of(^^sbi::eid, std::meta::access_context::current())) {
        if(!std::meta::is_variable(member)) {
            continue;
        }
        const uint64_t val = std::meta::extract<uint64_t>(member);
        if(std::ranges::contains(seen, val) ||
           !std::ranges::any_of(table, [val](const call_desc& e) { return e.eid == val; })) {
            return false;
        }
        seen.push_back(val);
    }
    return true;
}

}  // namespace detail

// Compile-time reflected SBI call table built from `sbi::abi`.
inline constexpr std::span<const call_desc> SBI_TABLE =
    std::define_static_array(detail::build_sbi_table());
inline constexpr size_t SBI_CALL_COUNT = SBI_TABLE.size();

static_assert(
    SBI_CALL_COUNT > 0,
    "sbi::abi: every function must have one sbi::call_id annotation, be noexcept, return sbi::Ret, and take <= 6 register-width scalar/enum args");
static_assert(detail::has_unique_call_ids(SBI_TABLE),
              "sbi::abi: duplicate (eid, fid) call_id annotation");
static_assert(detail::covers_all_eid_constants(SBI_TABLE),
              "sbi::eid: extension IDs must be unique and declared in sbi::abi");

// Look up an SBI call's reflected C symbol name (e.g. `"sbi_fwft_set"`) by
// (EID, FID), or `std::nullopt` when not registered in `sbi::abi`.
[[nodiscard]] constexpr std::optional<std::string_view> call_name(uint64_t eid,
                                                                  uint64_t fid) noexcept {
    template for(constexpr call_desc entry: SBI_TABLE) {
        if(eid == entry.eid && fid == entry.fid) {
            constexpr std::string_view sym = entry.name();
            return std::string_view{std::define_static_string(sym), sym.size()};
        }
    }
    return std::nullopt;
}

}  // namespace sbi
