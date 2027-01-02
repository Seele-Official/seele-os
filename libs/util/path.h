#pragma once

// Freestanding constexpr lexical POSIX path library (`PathView` and `BasicPath<N>`).
//
// Zero dynamic allocation, no exceptions, no RTTI, and no dependency on `uapi/*`,
// so the same header builds cleanly for both the RV64GC kernel and host tools/tests.
//
// Decomposition (`parent_path`, `filename`, `stem`, `extension`) and composition
// (`append`, `join`, `remove_filename`, `replace_filename`, `lexically_normal`,
// `lexically_relative`) follow `std::filesystem::path` POSIX semantics while
// reporting errors via `std::expected<..., PathError>` / `std::optional<...>`.
//
// Capability boundary: `PathView` intentionally permits bidirectional implicit
// conversions with `std::string_view` (and implicit construction from `const
// char*`, `FixedString<N>`, `BasicPath<N>`, and host `std::string`) for call-site
// ergonomics. It documents path intent and provides lexical operations rather
// than acting as a hard compile-time type barrier against arbitrary strings.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(SEELE_HOST)
#include <filesystem>
#include <string>
#endif

#include "util/ascii.h"
#include "util/assert.h"
#include "util/fixed_string.h"
#include "util/format.h"

enum class PathError : uint8_t {
    Empty,
    EmbeddedNul,
    InvalidName,
    SegmentTooLong,
    PathTooLong,
};

namespace path_detail {

[[nodiscard]] constexpr bool sv_equal(std::string_view a,
                                      std::string_view b,
                                      bool ignore_case) noexcept {
    return ignore_case ? ascii::iequals(a, b) : a == b;
}

[[nodiscard]] constexpr bool has_nul(std::string_view sv) noexcept {
    for(char ch: sv) {
        if(ch == '\0') {
            return true;
        }
    }
    return false;
}

// Non-throwing freestanding slice helpers (avoids `std::string_view::substr()`,
// whose bounds check references `std::__throw_out_of_range_fmt` / `std::terminate`).
[[nodiscard]] constexpr std::string_view slice(std::string_view sv,
                                               std::size_t pos,
                                               std::size_t len) noexcept {
    SEELE_DASSERT(pos <= sv.size() && len <= sv.size() - pos, "path_detail::slice: out of range");
    return len == 0 ? std::string_view{} : std::string_view{sv.data() + pos, len};
}

[[nodiscard]] constexpr std::string_view slice_from(std::string_view sv, std::size_t pos) noexcept {
    SEELE_DASSERT(pos <= sv.size(), "path_detail::slice_from: out of range");
    return slice(sv, pos, sv.size() - pos);
}

}  // namespace path_detail

inline constexpr std::size_t DEFAULT_PATH_CAPACITY = 256;

template <std::size_t Capacity>
class BasicPath;

// Non-owning constexpr view over a POSIX-style path string.
class PathView {
public:
    // Forward iterator over path components (or non-empty segments when
    // constructed via `SegmentRange`).
    class Iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = std::string_view;
        using difference_type = std::ptrdiff_t;
        using reference = std::string_view;

        constexpr Iterator() noexcept = default;

        [[nodiscard]] constexpr std::string_view operator* () const noexcept {
            return path_detail::slice(m_view, m_pos, m_len);
        }

        constexpr Iterator& operator++ () noexcept {
            advance_from(m_pos + m_len);
            return *this;
        }

        constexpr Iterator operator++ (int) noexcept {
            Iterator prev = *this;
            ++(*this);
            return prev;
        }

        [[nodiscard]] friend constexpr bool operator== (const Iterator& lhs,
                                                        const Iterator& rhs) noexcept {
            return lhs.m_view.data() == rhs.m_view.data() && lhs.m_pos == rhs.m_pos &&
                   lhs.m_len == rhs.m_len;
        }

    private:
        friend class PathView;
        friend class SegmentRange;

        constexpr Iterator(std::string_view view, std::size_t pos, std::size_t len) noexcept :
            m_view(view), m_pos(pos), m_len(len) {}

        [[nodiscard]] static constexpr Iterator make_begin(std::string_view view,
                                                           bool include_root) noexcept {
            Iterator it{view, 0, 0};
            if(view.empty()) {
                return it;
            }
            if(include_root && view[0] == '/') {
                it.m_pos = 0;
                it.m_len = 1;
                return it;
            }
            it.advance_from(0);
            return it;
        }

        [[nodiscard]] static constexpr Iterator make_end(std::string_view view) noexcept {
            return Iterator{view, view.size(), 0};
        }

        constexpr void advance_from(std::size_t next) noexcept {
            while(next < m_view.size() && m_view[next] == '/') {
                ++next;
            }
            if(next >= m_view.size()) {
                m_pos = m_view.size();
                m_len = 0;
                return;
            }
            std::size_t end = next;
            while(end < m_view.size() && m_view[end] != '/') {
                ++end;
            }
            m_pos = next;
            m_len = end - next;
        }

        std::string_view m_view{};
        std::size_t m_pos = 0;
        std::size_t m_len = 0;
    };

    // Lightweight range yielding only non-empty '/'-delimited segments
    // (skipping root '/' and collapsing repeated or trailing slashes).
    class SegmentRange {
    public:
        constexpr explicit SegmentRange(std::string_view view) noexcept : m_view(view) {}

        [[nodiscard]] constexpr Iterator begin() const noexcept {
            return Iterator::make_begin(m_view, false);
        }

        [[nodiscard]] constexpr Iterator end() const noexcept {
            return Iterator::make_end(m_view);
        }

        [[nodiscard]] constexpr bool empty() const noexcept {
            return begin() == end();
        }

    private:
        std::string_view m_view{};
    };

    constexpr PathView() noexcept = default;

    constexpr PathView(std::string_view sv) noexcept : m_view(sv) {}

    constexpr PathView(const char* s) noexcept :
        m_view(s != nullptr ? std::string_view{s} : std::string_view{}) {}

    PathView(std::nullptr_t) = delete;

    template <std::size_t N>
    constexpr PathView(const FixedString<N>& s) noexcept : m_view(s.view()) {}

    template <std::size_t N>
    constexpr PathView(const BasicPath<N>& p) noexcept;

#if defined(SEELE_HOST)
    // Accept `std::string` directly without permitting `std::filesystem::path`
    // (whose `operator string_type()` creates a temporary `std::string` that
    // would dangle `m_view`).
    template <typename S>
        requires std::is_same_v<std::remove_cvref_t<S>, std::string>
    PathView(const S& s) noexcept : m_view(s) {}

    PathView(const std::filesystem::path&) = delete;
#endif

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return m_view;
    }

    [[nodiscard]] constexpr std::string_view string() const noexcept {
        return m_view;
    }

    [[nodiscard]] constexpr const char* data() const noexcept {
        return m_view.data();
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return m_view.size();
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return m_view.empty();
    }

    constexpr operator std::string_view() const noexcept {
        return m_view;
    }

    // Decomposition (POSIX `std::filesystem::path` semantics).

    [[nodiscard]] constexpr bool is_absolute() const noexcept {
        return !m_view.empty() && m_view.front() == '/';
    }

    [[nodiscard]] constexpr bool is_relative() const noexcept {
        return !is_absolute();
    }

    [[nodiscard]] constexpr bool has_root_directory() const noexcept {
        return is_absolute();
    }

    [[nodiscard]] constexpr PathView root_directory() const noexcept {
        return is_absolute() ? PathView{"/"} : PathView{};
    }

    [[nodiscard]] constexpr PathView relative_path() const noexcept {
        std::size_t i = 0;
        while(i < m_view.size() && m_view[i] == '/') {
            ++i;
        }
        return PathView{path_detail::slice_from(m_view, i)};
    }

    [[nodiscard]] constexpr bool has_relative_path() const noexcept {
        return !relative_path().empty();
    }

    // Strip trailing '/' characters while preserving "/" if the entire path
    // consists solely of slashes.
    [[nodiscard]] constexpr PathView without_trailing_slashes() const noexcept {
        std::size_t len = m_view.size();
        while(len > 1 && m_view[len - 1] == '/') {
            --len;
        }
        return PathView{path_detail::slice(m_view, 0, len)};
    }

    [[nodiscard]] constexpr PathView parent_path() const noexcept {
        if(m_view.empty()) {
            return {};
        }
        std::size_t end = m_view.size();
        if(m_view.back() != '/') {
            const std::size_t slash = m_view.rfind('/');
            if(slash == std::string_view::npos) {
                return {};
            }
            end = slash;
        }
        while(end > 0 && m_view[end - 1] == '/') {
            --end;
        }
        if(end == 0) {
            return is_absolute() ? PathView{"/"} : PathView{};
        }
        return PathView{path_detail::slice(m_view, 0, end)};
    }

    [[nodiscard]] constexpr bool has_parent_path() const noexcept {
        return !parent_path().empty();
    }

    [[nodiscard]] constexpr std::string_view filename() const noexcept {
        if(m_view.empty() || m_view.back() == '/') {
            return {};
        }
        const std::size_t slash = m_view.rfind('/');
        return (slash == std::string_view::npos) ? m_view
                                                 : path_detail::slice_from(m_view, slash + 1);
    }

    [[nodiscard]] constexpr bool has_filename() const noexcept {
        return !filename().empty();
    }

    [[nodiscard]] constexpr std::string_view stem() const noexcept {
        const std::string_view fn = filename();
        if(fn.empty() || fn == "." || fn == "..") {
            return fn;
        }
        const std::size_t dot = fn.rfind('.');
        if(dot == std::string_view::npos || dot == 0) {
            return fn;
        }
        return path_detail::slice(fn, 0, dot);
    }

    [[nodiscard]] constexpr bool has_stem() const noexcept {
        return !stem().empty();
    }

    [[nodiscard]] constexpr std::string_view extension() const noexcept {
        const std::string_view fn = filename();
        if(fn.empty() || fn == "." || fn == "..") {
            return {};
        }
        const std::size_t dot = fn.rfind('.');
        if(dot == std::string_view::npos || dot == 0) {
            return {};
        }
        return path_detail::slice_from(fn, dot);
    }

    [[nodiscard]] constexpr bool has_extension() const noexcept {
        return !extension().empty();
    }

    // Component iteration: yields "/" first when absolute, then each non-empty
    // '/'-delimited segment.
    [[nodiscard]] constexpr Iterator begin() const noexcept {
        return Iterator::make_begin(m_view, true);
    }

    [[nodiscard]] constexpr Iterator end() const noexcept {
        return Iterator::make_end(m_view);
    }

    [[nodiscard]] constexpr SegmentRange segments() const noexcept {
        return SegmentRange{m_view};
    }

    // Lexical inspection, comparison, and containment.

    // Validate a single path segment: non-empty (`Empty`), no embedded NUL
    // (`EmbeddedNul`), no `'/'` and not `"."`/`".."` (`InvalidName`), and
    // `name.size() <= max_len` (`SegmentTooLong`).
    [[nodiscard]] static constexpr std::expected<void, PathError>
        validate_segment(std::string_view name,
                         std::size_t max_len = DEFAULT_PATH_CAPACITY) noexcept {
        if(name.empty()) {
            return std::unexpected(PathError::Empty);
        }
        if(path_detail::has_nul(name)) {
            return std::unexpected(PathError::EmbeddedNul);
        }
        for(char ch: name) {
            if(ch == '/') {
                return std::unexpected(PathError::InvalidName);
            }
        }
        if(name == "." || name == "..") {
            return std::unexpected(PathError::InvalidName);
        }
        if(name.size() > max_len) {
            return std::unexpected(PathError::SegmentTooLong);
        }
        return {};
    }

    [[nodiscard]] static constexpr bool
        is_valid_segment(std::string_view name,
                         std::size_t max_len = DEFAULT_PATH_CAPACITY) noexcept {
        return validate_segment(name, max_len).has_value();
    }

    [[nodiscard]] constexpr bool has_slash() const noexcept {
        return m_view.find('/') != std::string_view::npos;
    }

    [[nodiscard]] constexpr bool has_dotdot() const noexcept {
        for(std::string_view seg: segments()) {
            if(seg == "..") {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool equals(PathView other, bool ignore_case = false) const noexcept {
        return path_detail::sv_equal(m_view, other.m_view, ignore_case);
    }

    // True if `*this` is lexically equal to or inside `base` on component
    // boundaries (e.g. "/a/b" and "/a" are subpaths of "/a", "/ab" is not;
    // every absolute path is a subpath of "/").
    [[nodiscard]] constexpr bool is_subpath_of(PathView base,
                                               bool ignore_case = false) const noexcept {
        return match_prefix_segments(base, false, ignore_case);
    }

    // True if `*this` is strictly beneath `base` on component boundaries (not
    // equal to `base`).
    [[nodiscard]] constexpr bool is_strict_subpath_of(PathView base,
                                                      bool ignore_case = false) const noexcept {
        return match_prefix_segments(base, true, ignore_case);
    }

    template <std::size_t Cap = DEFAULT_PATH_CAPACITY>
    [[nodiscard]] constexpr std::optional<BasicPath<Cap>>
        lexically_relative(PathView base, bool ignore_case = false) const noexcept;

    [[nodiscard]] friend constexpr bool operator== (PathView lhs, PathView rhs) noexcept {
        return lhs.m_view == rhs.m_view;
    }

    [[nodiscard]] friend constexpr bool operator== (PathView lhs, std::string_view rhs) noexcept {
        return lhs.m_view == rhs;
    }

    [[nodiscard]] friend constexpr bool operator== (PathView lhs, const char* rhs) noexcept {
        return rhs != nullptr && lhs.m_view == std::string_view{rhs};
    }

#if defined(SEELE_HOST)
    [[nodiscard]] friend bool operator== (PathView lhs, const std::string& rhs) noexcept {
        return lhs.m_view == rhs;
    }
#endif

private:
    [[nodiscard]] constexpr bool match_prefix_segments(PathView base,
                                                       bool strict,
                                                       bool ignore_case) const noexcept {
        if(empty() || base.empty() || is_absolute() != base.is_absolute()) {
            return false;
        }
        const SegmentRange this_segs = segments();
        const SegmentRange base_segs = base.segments();
        Iterator it = this_segs.begin();
        const Iterator it_end = this_segs.end();
        Iterator bit = base_segs.begin();
        const Iterator bit_end = base_segs.end();
        while(bit != bit_end) {
            if(it == it_end || !path_detail::sv_equal(*it, *bit, ignore_case)) {
                return false;
            }
            ++it;
            ++bit;
        }
        return strict ? (it != it_end) : true;
    }

    std::string_view m_view{};
};

// Fixed-capacity, always-NUL-terminated owning lexical path.
template <std::size_t Capacity>
class BasicPath {
public:
    static constexpr std::size_t CAPACITY = Capacity;

    constexpr BasicPath() noexcept = default;

    // Construct from `path`. Precondition: `path.size() <= Capacity`.
    constexpr explicit BasicPath(PathView path) noexcept : m_buf(path.view()) {}

    [[nodiscard]] static constexpr std::expected<BasicPath, PathError>
        from(PathView path) noexcept {
        if(path_detail::has_nul(path.view())) {
            return std::unexpected(PathError::EmbeddedNul);
        }
        BasicPath out{};
        if(!out.m_buf.assign(path.view())) {
            return std::unexpected(PathError::PathTooLong);
        }
        return out;
    }

    // Populate a new path directly in inline storage without an intermediate
    // buffer. Invokes `op(std::span<char>) -> std::size_t` with `max_len`
    // writable slots and validates the resulting bytes for embedded NULs.
    // Returns `PathTooLong` (without calling `op`) if `max_len > Capacity`,
    // or `EmbeddedNul` if any written byte is '\0'.
    template <typename Fn>
    [[nodiscard]] static constexpr std::expected<BasicPath, PathError> build(std::size_t max_len,
                                                                             Fn&& op) noexcept {
        if(max_len > Capacity) {
            return std::unexpected(PathError::PathTooLong);
        }
        BasicPath out{};
        const bool ok = out.m_buf.resize_and_overwrite(max_len, std::forward<Fn>(op));
        SEELE_ASSERT(ok, "BasicPath::build: unexpected capacity mismatch");
        if(path_detail::has_nul(out.m_buf.view())) {
            return std::unexpected(PathError::EmbeddedNul);
        }
        return out;
    }

    constexpr operator std::string_view() const noexcept {
        return m_buf.view();
    }

    [[nodiscard]] constexpr const char* c_str() const noexcept {
        return m_buf.c_str();
    }

    [[nodiscard]] constexpr const char* data() const noexcept {
        return m_buf.data();
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return m_buf.size();
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return m_buf.empty();
    }

    constexpr void clear() noexcept {
        m_buf.clear();
    }

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return m_buf.view();
    }

    [[nodiscard]] constexpr PathView as_view() const noexcept {
        return PathView{m_buf.view()};
    }

    // Forwarded `PathView` observers.

    [[nodiscard]] constexpr bool is_absolute() const noexcept {
        return as_view().is_absolute();
    }

    [[nodiscard]] constexpr bool is_relative() const noexcept {
        return as_view().is_relative();
    }

    [[nodiscard]] constexpr bool has_root_directory() const noexcept {
        return as_view().has_root_directory();
    }

    [[nodiscard]] constexpr bool has_relative_path() const noexcept {
        return as_view().has_relative_path();
    }

    [[nodiscard]] constexpr bool has_parent_path() const noexcept {
        return as_view().has_parent_path();
    }

    [[nodiscard]] constexpr bool has_filename() const noexcept {
        return as_view().has_filename();
    }

    [[nodiscard]] constexpr bool has_stem() const noexcept {
        return as_view().has_stem();
    }

    [[nodiscard]] constexpr bool has_extension() const noexcept {
        return as_view().has_extension();
    }

    [[nodiscard]] constexpr PathView root_directory() const noexcept {
        return as_view().root_directory();
    }

    [[nodiscard]] constexpr PathView relative_path() const noexcept {
        return as_view().relative_path();
    }

    [[nodiscard]] constexpr PathView without_trailing_slashes() const noexcept {
        return as_view().without_trailing_slashes();
    }

    [[nodiscard]] constexpr PathView parent_path() const noexcept {
        return as_view().parent_path();
    }

    [[nodiscard]] constexpr std::string_view filename() const noexcept {
        return as_view().filename();
    }

    [[nodiscard]] constexpr std::string_view stem() const noexcept {
        return as_view().stem();
    }

    [[nodiscard]] constexpr std::string_view extension() const noexcept {
        return as_view().extension();
    }

    [[nodiscard]] constexpr PathView::Iterator begin() const noexcept {
        return as_view().begin();
    }

    [[nodiscard]] constexpr PathView::Iterator end() const noexcept {
        return as_view().end();
    }

    [[nodiscard]] constexpr PathView::SegmentRange segments() const noexcept {
        return as_view().segments();
    }

    [[nodiscard]] constexpr bool has_slash() const noexcept {
        return as_view().has_slash();
    }

    [[nodiscard]] constexpr bool has_dotdot() const noexcept {
        return as_view().has_dotdot();
    }

    [[nodiscard]] constexpr bool equals(PathView other, bool ignore_case = false) const noexcept {
        return as_view().equals(other, ignore_case);
    }

    [[nodiscard]] constexpr bool is_subpath_of(PathView base,
                                               bool ignore_case = false) const noexcept {
        return as_view().is_subpath_of(base, ignore_case);
    }

    [[nodiscard]] constexpr bool is_strict_subpath_of(PathView base,
                                                      bool ignore_case = false) const noexcept {
        return as_view().is_strict_subpath_of(base, ignore_case);
    }

    template <std::size_t OutCap = Capacity>
    [[nodiscard]] constexpr std::optional<BasicPath<OutCap>>
        lexically_relative(PathView base, bool ignore_case = false) const noexcept {
        return as_view().template lexically_relative<OutCap>(base, ignore_case);
    }

    // Checked path composition (`std::filesystem::path::operator/=` semantics).
    // If `rhs` is absolute or `lhs` is empty, the result is `rhs`; if `rhs` is
    // empty, the result is `lhs`; otherwise joins with a single '/'.
    [[nodiscard]] static constexpr std::expected<BasicPath, PathError> join(PathView lhs,
                                                                            PathView rhs) noexcept {
        if(path_detail::has_nul(lhs.view()) || path_detail::has_nul(rhs.view())) {
            return std::unexpected(PathError::EmbeddedNul);
        }
        if(rhs.is_absolute() || lhs.empty()) {
            return from(rhs);
        }
        BasicPath out{};
        if(!out.m_buf.assign(lhs.view())) {
            return std::unexpected(PathError::PathTooLong);
        }
        if(rhs.empty()) {
            return out;
        }
        if(out.m_buf[out.m_buf.size() - 1] != '/') {
            if(!out.m_buf.push_back('/')) {
                return std::unexpected(PathError::PathTooLong);
            }
        }
        if(!out.m_buf.append(rhs.view())) {
            return std::unexpected(PathError::PathTooLong);
        }
        return out;
    }

    // Mutate `*this` in place with `join(*this, rhs)`. On error `*this` is
    // left unchanged.
    [[nodiscard]] constexpr std::expected<void, PathError> append(PathView rhs) noexcept {
        auto joined = join(as_view(), rhs);
        if(!joined.has_value()) {
            return std::unexpected(joined.error());
        }
        *this = *joined;
        return {};
    }

    // Append a strict single child segment onto `*this`, returning a new path.
    // Rejects empty `name` (`Empty`), embedded NUL (`EmbeddedNul`), `'/'` or
    // `"."`/`".."` (`InvalidName`), `name.size() > max_segment_len`
    // (`SegmentTooLong`), and capacity overflow (`PathTooLong`).
    [[nodiscard]] constexpr std::expected<BasicPath, PathError>
        join_child(std::string_view name, std::size_t max_segment_len = Capacity) const noexcept {
        if(name.empty()) {
            return std::unexpected(PathError::Empty);
        }
        if(path_detail::has_nul(m_buf.view())) {
            return std::unexpected(PathError::EmbeddedNul);
        }
        if(auto valid = PathView::validate_segment(name, max_segment_len); !valid.has_value()) {
            return std::unexpected(valid.error());
        }

        BasicPath out{};
        if(!m_buf.empty()) {
            out.m_buf = m_buf;
            if(out.m_buf[out.m_buf.size() - 1] != '/') {
                if(!out.m_buf.push_back('/')) {
                    return std::unexpected(PathError::PathTooLong);
                }
            }
        }
        if(!out.m_buf.append(name)) {
            return std::unexpected(PathError::PathTooLong);
        }
        return out;
    }

    // Strip the final filename component in place (keeping any preceding '/').
    constexpr BasicPath& remove_filename() noexcept {
        const std::size_t fn_len = filename().size();
        if(fn_len > 0) {
            m_buf.truncate(m_buf.size() - fn_len);
        }
        return *this;
    }

    // Atomically replace the filename component in place; leaves `*this`
    // unchanged on error.
    [[nodiscard]] constexpr std::expected<void, PathError>
        replace_filename(std::string_view replacement) noexcept {
        BasicPath copy = *this;
        copy.remove_filename();
        auto res = copy.append(PathView{replacement});
        if(!res.has_value()) {
            return std::unexpected(res.error());
        }
        *this = copy;
        return {};
    }

    // Lexically normalize `.`, `..`, repeated slashes, and trailing slashes
    // (preserving "/" for root). Clamps `..` at "/" for absolute paths and
    // preserves leading `..` components for relative paths.
    [[nodiscard]] constexpr std::expected<BasicPath, PathError>
        lexically_normal(std::size_t max_segment_len = Capacity) const noexcept {
        if(path_detail::has_nul(m_buf.view())) {
            return std::unexpected(PathError::EmbeddedNul);
        }
        if(m_buf.empty()) {
            return BasicPath{};
        }

        const bool abs = is_absolute();
        BasicPath out{};
        if(abs) {
            if(!out.m_buf.push_back('/')) {
                return std::unexpected(PathError::PathTooLong);
            }
        }

        std::size_t depth = 0;
        for(std::string_view seg: segments()) {
            if(seg == ".") {
                continue;
            }
            if(seg == "..") {
                if(depth > 0) {
                    const std::string_view v = out.view();
                    const std::size_t slash = v.rfind('/');
                    if(slash == std::string_view::npos) {
                        out.m_buf.clear();
                    } else if(abs && slash == 0) {
                        out.m_buf.truncate(1);
                    } else {
                        out.m_buf.truncate(slash);
                    }
                    --depth;
                } else if(!abs) {
                    if(!out.empty() && !out.m_buf.push_back('/')) {
                        return std::unexpected(PathError::PathTooLong);
                    }
                    if(!out.m_buf.append("..")) {
                        return std::unexpected(PathError::PathTooLong);
                    }
                }
                continue;
            }
            if(seg.size() > max_segment_len) {
                return std::unexpected(PathError::SegmentTooLong);
            }
            if(!out.empty() && out.view().back() != '/') {
                if(!out.m_buf.push_back('/')) {
                    return std::unexpected(PathError::PathTooLong);
                }
            }
            if(!out.m_buf.append(seg)) {
                return std::unexpected(PathError::PathTooLong);
            }
            ++depth;
        }

        if(!abs && out.empty()) {
            if(!out.m_buf.push_back('.')) {
                return std::unexpected(PathError::PathTooLong);
            }
        }
        return out;
    }

    // Resolve `input` lexically against absolute `base_abs`, clamping `..` at
    // "/". Precondition: `base_abs.is_absolute()`.
    [[nodiscard]] static constexpr std::expected<BasicPath, PathError>
        resolve(PathView base_abs,
                PathView input,
                std::size_t max_segment_len = Capacity) noexcept {
        SEELE_ASSERT(base_abs.is_absolute(), "BasicPath::resolve: base_abs must be absolute");
        if(input.empty()) {
            return std::unexpected(PathError::Empty);
        }
        if(path_detail::has_nul(base_abs.view()) || path_detail::has_nul(input.view())) {
            return std::unexpected(PathError::EmbeddedNul);
        }

        BasicPath out{};
        if(!out.m_buf.push_back('/')) {
            return std::unexpected(PathError::PathTooLong);
        }

        const auto feed = [&](PathView raw) constexpr noexcept -> std::expected<void, PathError> {
            for(std::string_view seg: raw.segments()) {
                if(seg == ".") {
                    continue;
                }
                if(seg == "..") {
                    const std::string_view v = out.view();
                    if(v.size() > 1) {
                        const std::size_t slash = v.rfind('/');
                        if(slash == 0) {
                            out.m_buf.truncate(1);
                        } else if(slash != std::string_view::npos) {
                            out.m_buf.truncate(slash);
                        }
                    }
                    continue;
                }
                if(seg.size() > max_segment_len) {
                    return std::unexpected(PathError::SegmentTooLong);
                }
                if(out.size() > 1 && !out.m_buf.push_back('/')) {
                    return std::unexpected(PathError::PathTooLong);
                }
                if(!out.m_buf.append(seg)) {
                    return std::unexpected(PathError::PathTooLong);
                }
            }
            return {};
        };

        if(input.is_relative()) {
            if(auto res = feed(base_abs); !res.has_value()) {
                return std::unexpected(res.error());
            }
        }
        if(auto res = feed(input); !res.has_value()) {
            return std::unexpected(res.error());
        }
        return out;
    }

#if defined(SEELE_HOST)
    [[nodiscard]] static std::expected<BasicPath, PathError>
        from_std_path(const std::filesystem::path& p) {
        const std::string generic = p.generic_string();
        return from(generic);
    }

    [[nodiscard]] std::filesystem::path to_std_path() const {
        return std::filesystem::path{m_buf.view()};
    }
#endif

private:
    FixedString<Capacity> m_buf{};
};

using Path = BasicPath<DEFAULT_PATH_CAPACITY>;

template <std::size_t N>
constexpr PathView::PathView(const BasicPath<N>& p) noexcept : m_view(p.view()) {}

template <std::size_t Cap>
constexpr std::optional<BasicPath<Cap>>
    PathView::lexically_relative(PathView base, bool ignore_case) const noexcept {
    if(empty() || base.empty() || is_absolute() != base.is_absolute()) {
        return std::nullopt;
    }
    if(path_detail::has_nul(m_view) || path_detail::has_nul(base.m_view)) {
        return std::nullopt;
    }

    const SegmentRange this_segs = segments();
    const SegmentRange base_segs = base.segments();
    Iterator it = this_segs.begin();
    const Iterator it_end = this_segs.end();
    Iterator bit = base_segs.begin();
    const Iterator bit_end = base_segs.end();

    while(it != it_end && bit != bit_end && path_detail::sv_equal(*it, *bit, ignore_case)) {
        ++it;
        ++bit;
    }

    if(it == it_end && bit == bit_end) {
        auto dot = BasicPath<Cap>::from(".");
        return dot ? std::optional<BasicPath<Cap>>{*dot} : std::nullopt;
    }

    std::ptrdiff_t up_count = 0;
    for(; bit != bit_end; ++bit) {
        if(*bit == "..") {
            --up_count;
        } else if(*bit != ".") {
            ++up_count;
        }
    }
    if(up_count < 0) {
        return std::nullopt;
    }
    if(up_count == 0 && it == it_end) {
        auto dot = BasicPath<Cap>::from(".");
        return dot ? std::optional<BasicPath<Cap>>{*dot} : std::nullopt;
    }

    BasicPath<Cap> out{};
    for(std::ptrdiff_t i = 0; i < up_count; ++i) {
        if(!out.append("..").has_value()) {
            return std::nullopt;
        }
    }
    for(; it != it_end; ++it) {
        if(!out.append(*it).has_value()) {
            return std::nullopt;
        }
    }
    return out;
}

template <std::size_t Cap1, std::size_t Cap2>
[[nodiscard]] constexpr bool operator== (const BasicPath<Cap1>& lhs,
                                         const BasicPath<Cap2>& rhs) noexcept {
    return lhs.view() == rhs.view();
}

template <std::size_t Cap>
[[nodiscard]] constexpr bool operator== (const BasicPath<Cap>& lhs, PathView rhs) noexcept {
    return lhs.view() == rhs.view();
}

template <std::size_t Cap>
[[nodiscard]] constexpr bool operator== (const BasicPath<Cap>& lhs, std::string_view rhs) noexcept {
    return lhs.view() == rhs;
}

template <std::size_t Cap>
[[nodiscard]] constexpr bool operator== (const BasicPath<Cap>& lhs, const char* rhs) noexcept {
    return rhs != nullptr && lhs.view() == std::string_view{rhs};
}

#if defined(SEELE_HOST)
template <std::size_t Cap>
[[nodiscard]] bool operator== (const BasicPath<Cap>& lhs, const std::string& rhs) noexcept {
    return lhs.view() == rhs;
}
#endif

template <>
struct formatter<PathView> : formatter<std::string_view> {
    constexpr void format(const PathView& value, FormatSink& out) const noexcept {
        formatter<std::string_view>::format(value.view(), out);
    }
};

template <std::size_t Capacity>
struct formatter<BasicPath<Capacity>> : formatter<std::string_view> {
    constexpr void format(const BasicPath<Capacity>& value, FormatSink& out) const noexcept {
        formatter<std::string_view>::format(value.view(), out);
    }
};
