#pragma once

// Header-only RISC-V ISA extension and PLIC interrupt-context helpers over
// `fdt::Tree` / `fdt::Node`.
//
// Deliberately depends only on standard headers and `fdt/fdt.h` so host tests
// can exercise these parsers directly without pulling in kernel headers.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "fdt/fdt.h"

namespace platform {
namespace detail {

[[nodiscard]] constexpr bool is_ascii_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr char ascii_to_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if(a.size() != b.size()) {
        return false;
    }
    for(size_t i = 0; i < a.size(); ++i) {
        if(ascii_to_lower(a[i]) != ascii_to_lower(b[i])) {
            return false;
        }
    }
    return true;
}

// Strip a trailing RISC-V ISA version suffix of the form `<major>p<minor>`
// (e.g. `sstc1p0` -> `sstc`), while preserving digits that belong to an
// extension name (e.g. `sv39` -> `sv39`).
[[nodiscard]] constexpr std::string_view strip_isa_version(std::string_view token) noexcept {
    size_t i = token.size();
    while(i > 0 && is_ascii_digit(token[i - 1])) {
        --i;
    }
    if(i < token.size() && i > 0 && ascii_to_lower(token[i - 1]) == 'p') {
        const size_t p_pos = i - 1;
        size_t j = p_pos;
        while(j > 0 && is_ascii_digit(token[j - 1])) {
            --j;
        }
        if(j < p_pos && j > 0) {
            return std::string_view{token.data(), j};
        }
    }
    return token;
}

}  // namespace detail

// Return true if the RISC-V ISA string contains multi-letter extension `ext`
// (ASCII case-insensitive), ignoring any trailing `<major>p<minor>` version
// suffix on underscore-separated tokens.
[[nodiscard]] constexpr bool isa_string_has_extension(std::string_view isa,
                                                      std::string_view ext) noexcept {
    if(isa.empty() || ext.empty()) {
        return false;
    }

    // Multi-letter extensions always follow the initial base ISA token and '_'.
    size_t pos = isa.find('_');
    if(pos == std::string_view::npos) {
        return false;
    }

    while(pos < isa.size()) {
        while(pos < isa.size() && isa[pos] == '_') {
            ++pos;
        }
        if(pos >= isa.size()) {
            break;
        }
        const size_t start = pos;
        while(pos < isa.size() && isa[pos] != '_') {
            ++pos;
        }
        const std::string_view token{isa.data() + start, pos - start};
        if(detail::ascii_iequals(detail::strip_isa_version(token), ext)) {
            return true;
        }
    }
    return false;
}

// Return true if `/cpus/cpu@N` advertises `ext` via `riscv,isa-extensions`
// (checked first when present) or falls back to `riscv,isa` when absent.
[[nodiscard]] inline bool cpu_node_has_extension(fdt::Node cpu, std::string_view ext) noexcept {
    if(!cpu || ext.empty()) {
        return false;
    }

    if(const fdt::Property exts = cpu.property("riscv,isa-extensions")) {
        for(const std::string_view item: exts.strings()) {
            if(detail::ascii_iequals(item, ext)) {
                return true;
            }
        }
        return false;
    }

    if(const auto isa = cpu.property("riscv,isa").string()) {
        return isa_string_has_extension(*isa, ext);
    }
    return false;
}

// Resolve a PLIC context index for `hartid` and interrupt line `irq_code`
// (default 9 = supervisor external interrupt, SEIP) from `interrupts-extended`.
[[nodiscard]] inline std::optional<uint32_t> resolve_plic_context(const fdt::Tree& tree,
                                                                  fdt::Node plic,
                                                                  uint64_t hartid,
                                                                  uint32_t irq_code = 9) noexcept {
    if(!tree.valid() || !plic) {
        return std::nullopt;
    }

    const auto bytes = plic.property("interrupts-extended").bytes();
    size_t offset = 0;
    uint32_t context = 0;

    while(offset + sizeof(uint32_t) <= bytes.size()) {
        const uint32_t phandle = fdt::be32(bytes.data() + offset);
        offset += sizeof(uint32_t);

        // Phandle 0 marks a skipped/placeholder context slot with zero cells.
        if(phandle == 0) {
            ++context;
            continue;
        }

        const fdt::Node intc = tree.by_phandle(phandle);
        if(!intc) {
            return std::nullopt;
        }

        const auto cells = intc.property("#interrupt-cells").u32();
        if(!cells || *cells == 0 || *cells > 4) {
            return std::nullopt;
        }

        const size_t cell_bytes = static_cast<size_t>(*cells) * sizeof(uint32_t);
        if(cell_bytes > bytes.size() - offset) {
            return std::nullopt;
        }

        const uint32_t irq = fdt::be32(bytes.data() + offset);
        offset += cell_bytes;

        if(*cells == 1 && intc.enabled() && intc.is_compatible("riscv,cpu-intc") &&
           irq == irq_code) {
            const fdt::Node cpu = intc.parent();
            if(cpu && cpu.basename() == "cpu" && cpu.enabled() && cpu.reg_address() == hartid) {
                return context;
            }
        }
        ++context;
    }
    return std::nullopt;
}

}  // namespace platform
