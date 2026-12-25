#pragma once

// Lexical path normalization and splitting helpers for Plan 9-style paths.
//
// Because symlinks and hardlinks are excluded by design, `..` is always
// resolved lexically against the canonical absolute base path of a `Chan`.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "fs/types.h"
#include "uapi/syscall.h"
#include "util/assert.h"
#include "util/result.h"

namespace fs {

struct split_path {
    std::string_view parent;
    std::string_view name;
};

// Return true if any '/'-delimited component of `path` equals "..".
[[nodiscard]] constexpr bool has_dotdot_component(std::string_view path) noexcept {
    std::size_t i = 0;
    while(i < path.size()) {
        while(i < path.size() && path[i] == '/') {
            ++i;
        }
        const std::size_t start = i;
        while(i < path.size() && path[i] != '/') {
            ++i;
        }
        if(i > start && std::string_view{path.data() + start, i - start} == "..") {
            return true;
        }
    }
    return false;
}

namespace path_detail {

[[nodiscard]] constexpr bool append_segment(PathBuf& out, std::string_view seg) noexcept {
    if(seg == ".") {
        return true;
    }
    if(seg == "..") {
        // Pop the trailing component while clamping at root "/".
        const std::string_view view = out.view();
        if(view.size() <= 1) {
            return true;
        }
        const std::size_t slash = view.rfind('/');
        if(slash == 0) {
            out.truncate(1);
        } else if(slash != std::string_view::npos) {
            out.truncate(slash);
        }
        return true;
    }
    if(out.size() > 1) {
        if(!out.push_back('/')) {
            return false;
        }
    }
    return out.append(seg);
}

[[nodiscard]] inline Result<void> append_path_segments(PathBuf& out,
                                                       std::string_view raw) noexcept {
    std::size_t i = 0;
    while(i < raw.size()) {
        while(i < raw.size() && raw[i] == '/') {
            ++i;
        }
        const std::size_t start = i;
        while(i < raw.size() && raw[i] != '/') {
            if(raw[i] == '\0') {
                return std::unexpected(uapi::err::INVAL);
            }
            ++i;
        }
        if(i == start) {
            continue;
        }
        const std::string_view seg{raw.data() + start, i - start};
        if(seg != "." && seg != ".." && seg.size() > NAME_MAX) {
            return std::unexpected(uapi::err::NAMETOOLONG);
        }
        if(!append_segment(out, seg)) {
            return std::unexpected(uapi::err::NAMETOOLONG);
        }
    }
    return {};
}

}  // namespace path_detail

// Resolve `input` lexically against canonical absolute `base_abs`.
// Precondition: `base_abs` is non-empty and starts with '/'. Collapses
// repeated slashes, ignores ".", pops on ".." (clamped at "/"), enforces
// NAME_MAX/PATH_MAX, rejects empty/NUL `input`, and omits any trailing slash
// except for "/".
[[nodiscard]] inline Result<PathBuf> normalize_path(std::string_view base_abs,
                                                    std::string_view input) noexcept {
    SEELE_ASSERT(!base_abs.empty() && base_abs[0] == '/',
                 "normalize_path: base_abs must be absolute");
    if(input.empty()) {
        return std::unexpected(uapi::err::INVAL);
    }

    PathBuf out{"/"};

    if(input[0] != '/') {
        SEELE_TRY_VOID(path_detail::append_path_segments(out, base_abs));
    }
    SEELE_TRY_VOID(path_detail::append_path_segments(out, input));
    return out;
}

// Split a canonical absolute path (no trailing slash unless "/") into its
// parent directory path and final component name.
// Precondition: `canonical_path` is non-empty, starts with '/', and has no
// trailing '/' unless it is "/". Returns EINVAL for "/".
[[nodiscard]] inline Result<split_path>
    split_parent_and_name(std::string_view canonical_path) noexcept {
    SEELE_ASSERT(!canonical_path.empty() && canonical_path[0] == '/' &&
                     (canonical_path.size() == 1 || canonical_path.back() != '/'),
                 "split_parent_and_name: non-canonical path");
    if(canonical_path.size() == 1) {
        return std::unexpected(uapi::err::INVAL);
    }
    const std::size_t slash = canonical_path.rfind('/');
    const std::string_view parent =
        (slash == 0) ? "/" : std::string_view{canonical_path.data(), slash};
    const std::string_view name{canonical_path.data() + slash + 1,
                                canonical_path.size() - slash - 1};
    SEELE_ASSERT(is_valid_name(name), "split_parent_and_name: invalid canonical component");
    return split_path{.parent = parent, .name = name};
}

}  // namespace fs
