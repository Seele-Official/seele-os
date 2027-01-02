#pragma once

// Freestanding bootarg parsing, iterative glob matching, and case filter
// evaluation for KTest v2.
//
// All operations are `constexpr`, perform zero heap allocation, avoid
// `std::string_view::substr()`, and run in O(1) stack space.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "ktest/suite.h"

namespace ktest {

// Parsed KTest runner options extracted from kernel bootargs.
struct run_options {
    std::string_view filter{};
    bool list_only = false;
    bool verbose = false;
    bool fail_fast = false;
};

namespace filter_detail {

[[nodiscard]] constexpr bool is_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

[[nodiscard]] constexpr std::string_view cstr_view(const char* str) noexcept {
    if(str == nullptr) {
        return {};
    }
    size_t len = 0;
    while(str[len] != '\0') {
        ++len;
    }
    return std::string_view{str, len};
}

// Iterative `*` / `?` glob match against the virtual concatenation
// `left + sep + right` without allocating or copying into a temporary buffer.
[[nodiscard]] constexpr bool glob_match_joined(std::string_view pattern,
                                               std::string_view left,
                                               char sep,
                                               std::string_view right) noexcept {
    const size_t total = left.size() + 1 + right.size();
    const auto text_at = [left, sep, right](size_t idx) constexpr noexcept -> char {
        if(idx < left.size()) {
            return left[idx];
        }
        if(idx == left.size()) {
            return sep;
        }
        return right[idx - left.size() - 1];
    };

    size_t p = 0;
    size_t t = 0;
    size_t star_p = std::string_view::npos;
    size_t star_t = 0;

    while(t < total) {
        if(p < pattern.size() && (pattern[p] == '?' || pattern[p] == text_at(t))) {
            ++p;
            ++t;
        } else if(p < pattern.size() && pattern[p] == '*') {
            star_p = p++;
            star_t = t;
        } else if(star_p != std::string_view::npos) {
            p = star_p + 1;
            t = ++star_t;
        } else {
            return false;
        }
    }

    while(p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

}  // namespace filter_detail

// Parse KTest runner options from a whitespace-delimited kernel command line:
//   - `test=<filter>` (`"all"` normalized to empty)
//   - `test_list=1` / `test_list=0`
//   - `test_verbose=1` / `test_verbose=0`
//   - `test_fail_fast=1` / `test_fail_fast=0`
[[nodiscard]] constexpr run_options parse_bootargs(std::string_view cmdline) noexcept {
    run_options opts{};
    size_t pos = 0;
    while(pos < cmdline.size()) {
        while(pos < cmdline.size() && filter_detail::is_space(cmdline[pos])) {
            ++pos;
        }
        if(pos >= cmdline.size()) {
            break;
        }
        const size_t start = pos;
        while(pos < cmdline.size() && !filter_detail::is_space(cmdline[pos])) {
            ++pos;
        }
        const std::string_view token{cmdline.data() + start, pos - start};

        constexpr std::string_view TEST_PREFIX = "test=";
        if(token.size() >= TEST_PREFIX.size() &&
           std::string_view{token.data(), TEST_PREFIX.size()} == TEST_PREFIX) {
            const std::string_view val{token.data() + TEST_PREFIX.size(),
                                       token.size() - TEST_PREFIX.size()};
            opts.filter = (val == "all") ? std::string_view{} : val;
        } else if(token == "test_list=1") {
            opts.list_only = true;
        } else if(token == "test_list=0") {
            opts.list_only = false;
        } else if(token == "test_verbose=1") {
            opts.verbose = true;
        } else if(token == "test_verbose=0") {
            opts.verbose = false;
        } else if(token == "test_fail_fast=1") {
            opts.fail_fast = true;
        } else if(token == "test_fail_fast=0") {
            opts.fail_fast = false;
        }
    }
    return opts;
}

// Iterative glob matcher supporting `*` (zero or more chars) and `?` (single
// char). Uses O(1) stack space with no recursion.
[[nodiscard]] constexpr bool glob_match(std::string_view pattern, std::string_view text) noexcept {
    size_t p = 0;
    size_t t = 0;
    size_t star_p = std::string_view::npos;
    size_t star_t = 0;

    while(t < text.size()) {
        if(p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if(p < pattern.size() && pattern[p] == '*') {
            star_p = p++;
            star_t = t;
        } else if(star_p != std::string_view::npos) {
            p = star_p + 1;
            t = ++star_t;
        } else {
            return false;
        }
    }

    while(p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

namespace filter_detail {

[[nodiscard]] constexpr bool matches_token(const test_case& tc, std::string_view token) noexcept {
    if(token == "all") {
        return true;
    }

    if(token[0] == '@') {
        const std::string_view tag_pat{token.data() + 1, token.size() - 1};
        if(tc.kind == CaseKind::Smp && glob_match(tag_pat, "smp")) {
            return true;
        }
        if(tc.kind == CaseKind::Single && glob_match(tag_pat, "single")) {
            return true;
        }
        const uint8_t count =
            tc.tag_count < MAX_TAGS ? tc.tag_count : static_cast<uint8_t>(MAX_TAGS);
        for(uint8_t i = 0; i < count; ++i) {
            if(tc.tags[i] != nullptr && glob_match(tag_pat, cstr_view(tc.tags[i]))) {
                return true;
            }
        }
        return false;
    }

    const std::string_view suite_sv = cstr_view(tc.suite);
    const std::string_view name_sv = cstr_view(tc.name);

    size_t sep = std::string_view::npos;
    for(size_t i = 0; i < token.size(); ++i) {
        if(token[i] == '.' || token[i] == ':') {
            sep = i;
            break;
        }
    }

    if(sep != std::string_view::npos) {
        const std::string_view suite_pat{token.data(), sep};
        const std::string_view name_pat{token.data() + sep + 1, token.size() - sep - 1};
        return glob_match(suite_pat, suite_sv) && glob_match(name_pat, name_sv);
    }

    return glob_match(token, suite_sv) || glob_match_joined(token, suite_sv, '.', name_sv);
}

}  // namespace filter_detail

// Evaluate a comma-separated KTest filter expression against `tc`.
//
// Rules:
//   - Empty filter or `"all"` matches every test case.
//   - Tokens prefixed with `-` are exclusions; other tokens are inclusions.
//   - When at least one inclusion token is present, `tc` must match at least
//     one inclusion AND zero exclusions.
//   - When only exclusion tokens are present, `tc` matches iff it matches zero
//     exclusions.
//   - `@<pat>` matches declared tags plus virtual tags `@smp` / `@single`.
//   - `<suite>.<name>` or `<suite>:<name>` matches suite and case separately.
//   - Bare `<pat>` matches either `suite` or `suite.name`.
[[nodiscard]] constexpr bool matches_filter(const test_case& tc, std::string_view filter) noexcept {
    if(filter.empty() || filter == "all") {
        return true;
    }

    bool has_inclusion = false;
    bool matched_inclusion = false;

    size_t pos = 0;
    while(pos <= filter.size()) {
        size_t end = pos;
        while(end < filter.size() && filter[end] != ',') {
            ++end;
        }
        const std::string_view token{filter.data() + pos, end - pos};
        pos = end + 1;

        if(token.empty()) {
            continue;
        }

        if(token[0] == '-') {
            const std::string_view sub{token.data() + 1, token.size() - 1};
            if(sub.empty()) {
                continue;
            }
            if(filter_detail::matches_token(tc, sub)) {
                return false;
            }
        } else {
            has_inclusion = true;
            if(!matched_inclusion && filter_detail::matches_token(tc, token)) {
                matched_inclusion = true;
            }
        }
    }

    return !has_inclusion || matched_inclusion;
}

}  // namespace ktest
