#pragma once

// Fixed-capacity, always-normalized set of half-open ranges
// (`[base, base + size)`) over any unsigned integer or unsigned-backed enum
// type, plus the underlying range value type and pure interval helpers.
//
// Invariant maintained by `RangeSet` after every operation:
//   - Stored intervals are non-empty (`base < range_end(base, size)`), sorted
//     by `base`, strictly disjoint, and non-adjacent (`end(i) < base(i + 1)`).
//   - Upper bounds saturate at the underlying integer's maximum value so
//     `range_fits(base, size)` holds for every stored interval.
//
// Header-only, constexpr, trivially destructible, and free of heap allocation,
// locking, or logging so the same type serves static kernel tables, user-space
// code, and host GoogleTest + ASan/UBSan tests. Intended for small
// fixed-capacity tables (linear O(N) scans over an inline `std::array`).

#include <array>
#include <concepts>
#include <cstddef>
#include <limits>
#include <span>
#include <type_traits>

#include "util/assert.h"

namespace range_detail {

// Only non-cv standard unsigned integer types are accepted (explicitly
// excluding `bool`, `char`, `wchar_t`, and `char{8,16,32}_t`).
template <typename T>
concept unsigned_integer = std::same_as<T, unsigned char> || std::same_as<T, unsigned short> ||
                           std::same_as<T, unsigned int> || std::same_as<T, unsigned long> ||
                           std::same_as<T, unsigned long long>;

template <typename T>
struct enum_unsigned_base {
    using type = void;
};

template <typename T>
    requires std::is_enum_v<T> && (!std::is_const_v<T>) && (!std::is_volatile_v<T>) &&
             unsigned_integer<std::underlying_type_t<T>>
struct enum_unsigned_base<T> {
    using type = std::underlying_type_t<T>;
};

template <typename T>
struct underlying_unsigned : enum_unsigned_base<T> {};

template <unsigned_integer T>
struct underlying_unsigned<T> {
    using type = T;
};

template <typename T>
using raw_t = typename underlying_unsigned<T>::type;

template <typename T>
[[nodiscard]] constexpr raw_t<T> to_raw(T value) noexcept {
    return static_cast<raw_t<T>>(value);
}

template <typename T>
[[nodiscard]] constexpr T from_raw(raw_t<T> value) noexcept {
    return static_cast<T>(value);
}

}  // namespace range_detail

template <typename T>
concept range_point = !std::same_as<range_detail::raw_t<T>, void>;

template <range_point T>
using range_size_t = range_detail::raw_t<T>;

// Half-open interval `[base, base + size)`.
template <range_point T>
struct value_range {
    using value_type = T;
    using size_type = range_size_t<T>;

    T base{};
    size_type size = 0;

    [[nodiscard]] constexpr bool operator== (const value_range&) const noexcept = default;
};

// True when `[begin, begin + size)` does not overflow `range_size_t<T>`.
template <range_point T>
[[nodiscard]] constexpr bool range_fits(T begin, range_size_t<T> size) noexcept {
    using Raw = range_size_t<T>;
    return size <= static_cast<Raw>(std::numeric_limits<Raw>::max() - range_detail::to_raw(begin));
}

template <range_point T>
[[nodiscard]] constexpr bool range_fits(value_range<T> range) noexcept {
    return range_fits(range.base, range.size);
}

// End of `[begin, begin + size)`, saturating at `std::numeric_limits<Raw>::max()`
// instead of wrapping.
template <range_point T>
[[nodiscard]] constexpr T range_end(T begin, range_size_t<T> size) noexcept {
    using Raw = range_size_t<T>;
    const Raw raw = range_fits(begin, size) ? static_cast<Raw>(range_detail::to_raw(begin) + size)
                                            : std::numeric_limits<Raw>::max();
    return range_detail::from_raw<T>(raw);
}

template <range_point T>
[[nodiscard]] constexpr T range_end(value_range<T> range) noexcept {
    return range_end(range.base, range.size);
}

namespace range_detail {

template <range_point T>
[[nodiscard]] constexpr bool
    is_sorted_non_overlapping(std::span<const value_range<T>> ranges) noexcept {
    using Raw = range_size_t<T>;
    bool has_prev = false;
    Raw prev_end = 0;
    for(const value_range<T>& r: ranges) {
        const Raw lo = to_raw(r.base);
        const Raw hi = to_raw(range_end(r));
        if(lo >= hi) {
            continue;
        }
        if(has_prev && lo < prev_end) {
            return false;
        }
        prev_end = hi;
        has_prev = true;
    }
    return true;
}

}  // namespace range_detail

// True when `[a_begin, a_end)` and `[b_begin, b_end)` share at least one point;
// empty ranges overlap nothing.
template <range_point T>
[[nodiscard]] constexpr bool ranges_overlap(T a_begin, T a_end, T b_begin, T b_end) noexcept {
    using Raw = range_size_t<T>;
    const Raw a_first = range_detail::to_raw(a_begin);
    const Raw a_last = range_detail::to_raw(a_end);
    const Raw b_first = range_detail::to_raw(b_begin);
    const Raw b_last = range_detail::to_raw(b_end);
    return a_first < a_last && b_first < b_last && a_first < b_last && b_first < a_last;
}

template <range_point T>
[[nodiscard]] constexpr bool ranges_overlap(value_range<T> a, value_range<T> b) noexcept {
    return ranges_overlap(a.base, range_end(a), b.base, range_end(b));
}

// True when `value` lies in `[begin, end)`.
template <range_point T>
[[nodiscard]] constexpr bool range_contains(T begin, T end, T value) noexcept {
    using Raw = range_size_t<T>;
    const Raw v = range_detail::to_raw(value);
    return range_detail::to_raw(begin) <= v && v < range_detail::to_raw(end);
}

template <range_point T>
[[nodiscard]] constexpr bool range_contains(value_range<T> range, T value) noexcept {
    return range_contains(range.base, range_end(range), value);
}

// Visit every non-empty half-open sub-range in the set difference `base \ cut`
// for sorted, non-overlapping half-open interval lists (empty intervals,
// including degenerate `{MAX, nonzero}` saturated ranges, are ignored).
template <range_point T, typename Fn>
    requires std::invocable<Fn&, value_range<T>>
constexpr void
    for_each_subtracted_range(std::span<const value_range<T>> base,
                              std::span<const value_range<T>> cut,
                              Fn&& fn) noexcept(std::is_nothrow_invocable_v<Fn&, value_range<T>>) {
    SEELE_DASSERT(range_detail::is_sorted_non_overlapping(base),
                  "for_each_subtracted_range: base ranges must be sorted and non-overlapping");
    SEELE_DASSERT(range_detail::is_sorted_non_overlapping(cut),
                  "for_each_subtracted_range: cut ranges must be sorted and non-overlapping");
    using Raw = range_size_t<T>;
    std::size_t cut_idx = 0;

    for(const value_range<T>& b: base) {
        Raw cur = range_detail::to_raw(b.base);
        const Raw b_end = range_detail::to_raw(range_end(b));
        if(cur >= b_end) {
            continue;
        }

        while(cut_idx < cut.size()) {
            const value_range<T>& c = cut[cut_idx];
            const Raw c_begin = range_detail::to_raw(c.base);
            const Raw c_end = range_detail::to_raw(range_end(c));
            if(c_begin >= c_end) {
                ++cut_idx;
                continue;
            }
            if(c_end <= cur) {
                ++cut_idx;
                continue;
            }
            if(c_begin >= b_end) {
                break;
            }
            if(c_begin > cur) {
                fn(value_range<T>{range_detail::from_raw<T>(cur), static_cast<Raw>(c_begin - cur)});
            }
            if(c_end >= b_end) {
                cur = b_end;
                break;
            }
            cur = c_end;
            ++cut_idx;
        }

        if(cur < b_end) {
            fn(value_range<T>{range_detail::from_raw<T>(cur), static_cast<Raw>(b_end - cur)});
        }
    }
}

// Convenience overload visiting every non-empty sub-range of `[first, last)`
// not covered by the sorted, non-overlapping intervals in `cut`.
template <range_point T, typename Fn>
    requires std::invocable<Fn&, value_range<T>>
constexpr void
    for_each_subtracted_range(T first,
                              T last,
                              std::span<const value_range<T>> cut,
                              Fn&& fn) noexcept(std::is_nothrow_invocable_v<Fn&, value_range<T>>) {
    using Raw = range_size_t<T>;
    const Raw lo = range_detail::to_raw(first);
    const Raw hi = range_detail::to_raw(last);
    if(lo >= hi) {
        return;
    }
    const value_range<T> single{first, static_cast<Raw>(hi - lo)};
    for_each_subtracted_range(std::span<const value_range<T>>{&single, 1}, cut, fn);
}

template <range_point T, std::size_t Capacity>
class RangeSet {
    static_assert(Capacity > 0, "RangeSet: Capacity must be greater than zero");

public:
    using Value = T;
    using Size = range_size_t<T>;
    using Range = value_range<T>;
    static constexpr std::size_t CAPACITY = Capacity;

    constexpr RangeSet() noexcept = default;
    ~RangeSet() noexcept = default;

    // Insert `range`, coalescing with any overlapping or adjacent intervals in
    // place. Overflowing bounds saturate at `std::numeric_limits<Size>::max()`
    // (making `{MAX, nonzero}` empty); callers needing to reject wrap must
    // validate `range_fits()` first. Empty (or saturated-to-empty) ranges are
    // ignored and return `true`. Merging into at least one existing interval
    // succeeds even when `size() == Capacity` (and may reduce `size()`).
    // Returns `false` without mutating the set only when `range` is strictly
    // disjoint from all entries and the set is already full.
    [[nodiscard]] constexpr bool insert(Range range) noexcept {
        if(range.size == 0) {
            return true;
        }
        const Size r_begin = range_detail::to_raw(range.base);
        const Size r_end = range_detail::to_raw(range_end(range));
        if(r_begin >= r_end) {
            return true;
        }

        // First existing interval whose end touches or passes `r_begin`.
        std::size_t lo = 0;
        while(lo < m_size && range_detail::to_raw(range_end(m_items[lo])) < r_begin) {
            ++lo;
        }

        // First existing interval starting strictly after `r_end`.
        std::size_t hi = lo;
        while(hi < m_size && range_detail::to_raw(m_items[hi].base) <= r_end) {
            ++hi;
        }

        if(lo < hi) {
            const Size first_begin = range_detail::to_raw(m_items[lo].base);
            const Size merged_begin = first_begin < r_begin ? first_begin : r_begin;
            const Size last_end = range_detail::to_raw(range_end(m_items[hi - 1]));
            const Size merged_end = last_end > r_end ? last_end : r_end;
            m_items[lo] = Range{range_detail::from_raw<T>(merged_begin),
                                static_cast<Size>(merged_end - merged_begin)};

            const std::size_t collapse = hi - lo - 1;
            if(collapse > 0) {
                for(std::size_t i = lo + 1; i + collapse < m_size; ++i) {
                    m_items[i] = m_items[i + collapse];
                }
                m_size -= collapse;
            }
            return true;
        }

        if(m_size == Capacity) {
            return false;
        }
        for(std::size_t i = m_size; i > lo; --i) {
            m_items[i] = m_items[i - 1];
        }
        m_items[lo] = Range{range_detail::from_raw<T>(r_begin), static_cast<Size>(r_end - r_begin)};
        ++m_size;
        return true;
    }

    [[nodiscard]] constexpr bool insert(T base, Size size) noexcept {
        return insert(Range{base, size});
    }

    // Remove `range` from the set. Overflowing bounds saturate at
    // `std::numeric_limits<Size>::max()` (making `{MAX, nonzero}` empty);
    // callers needing to reject wrap must validate `range_fits()` first. Empty
    // (or saturated-to-empty) ranges are ignored and return `true`.
    // Non-splitting removals (trim, exact erase, multi-interval erase) always
    // succeed. When `range` lies strictly inside a single stored interval
    // (splitting 1 interval into 2) and `size() == Capacity`, returns `false`
    // without mutating the set.
    [[nodiscard]] constexpr bool remove(Range range) noexcept {
        if(range.size == 0) {
            return true;
        }
        const Size r_begin = range_detail::to_raw(range.base);
        const Size r_end = range_detail::to_raw(range_end(range));
        if(r_begin >= r_end) {
            return true;
        }

        // First existing interval whose end passes strictly beyond `r_begin`.
        std::size_t lo = 0;
        while(lo < m_size && range_detail::to_raw(range_end(m_items[lo])) <= r_begin) {
            ++lo;
        }

        // First existing interval starting at or after `r_end`.
        std::size_t hi = lo;
        while(hi < m_size && range_detail::to_raw(m_items[hi].base) < r_end) {
            ++hi;
        }

        if(lo == hi) {
            return true;
        }

        const Size first_begin = range_detail::to_raw(m_items[lo].base);
        const Size last_end = range_detail::to_raw(range_end(m_items[hi - 1]));
        const bool keep_left = first_begin < r_begin;
        const bool keep_right = last_end > r_end;

        if(lo + 1 == hi && keep_left && keep_right) {
            if(m_size == Capacity) {
                return false;
            }
            for(std::size_t i = m_size; i > lo + 1; --i) {
                m_items[i] = m_items[i - 1];
            }
            m_items[lo] = Range{range_detail::from_raw<T>(first_begin),
                                static_cast<Size>(r_begin - first_begin)};
            m_items[lo + 1] =
                Range{range_detail::from_raw<T>(r_end), static_cast<Size>(last_end - r_end)};
            ++m_size;
            return true;
        }

        std::size_t write = lo;
        if(keep_left) {
            m_items[write++] = Range{range_detail::from_raw<T>(first_begin),
                                     static_cast<Size>(r_begin - first_begin)};
        }
        if(keep_right) {
            m_items[write++] =
                Range{range_detail::from_raw<T>(r_end), static_cast<Size>(last_end - r_end)};
        }
        if(write < hi) {
            for(std::size_t i = hi; i < m_size; ++i) {
                m_items[write + (i - hi)] = m_items[i];
            }
            m_size -= hi - write;
        }
        return true;
    }

    [[nodiscard]] constexpr bool remove(T base, Size size) noexcept {
        return remove(Range{base, size});
    }

    constexpr void clear() noexcept {
        m_size = 0;
    }

    // True when `point` lies in any stored interval `[base, end)`.
    [[nodiscard]] constexpr bool contains(T point) const noexcept {
        const Size p = range_detail::to_raw(point);
        for(std::size_t i = 0; i < m_size; ++i) {
            if(p < range_detail::to_raw(m_items[i].base)) {
                return false;
            }
            if(p < range_detail::to_raw(range_end(m_items[i]))) {
                return true;
            }
        }
        return false;
    }

    // True when `[begin, range_end(begin, size))` is fully covered by a single
    // stored interval. Overflowing bounds saturate at
    // `std::numeric_limits<Size>::max()` (making `{MAX, nonzero}` empty);
    // callers needing to reject wrap must validate `range_fits()` first. Empty
    // queries return `true`.
    [[nodiscard]] constexpr bool contains(T begin, Size size) const noexcept {
        const Size r_begin = range_detail::to_raw(begin);
        const Size r_end = range_detail::to_raw(range_end(begin, size));
        if(r_begin >= r_end) {
            return true;
        }
        for(std::size_t i = 0; i < m_size; ++i) {
            if(range_detail::to_raw(m_items[i].base) > r_begin) {
                return false;
            }
            if(range_detail::to_raw(range_end(m_items[i])) >= r_end) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool contains(Range range) const noexcept {
        return contains(range.base, range.size);
    }

    // True when `[begin, range_end(begin, size))` shares at least one point
    // with any stored interval. Overflowing bounds saturate at
    // `std::numeric_limits<Size>::max()` (making `{MAX, nonzero}` empty);
    // callers needing to reject wrap must validate `range_fits()` first. Empty
    // queries overlap nothing.
    [[nodiscard]] constexpr bool overlaps(T begin, Size size) const noexcept {
        const Size r_begin = range_detail::to_raw(begin);
        const Size r_end = range_detail::to_raw(range_end(begin, size));
        if(r_begin >= r_end) {
            return false;
        }
        for(std::size_t i = 0; i < m_size; ++i) {
            if(range_detail::to_raw(m_items[i].base) >= r_end) {
                return false;
            }
            if(range_detail::to_raw(range_end(m_items[i])) > r_begin) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool overlaps(Range range) const noexcept {
        return overlaps(range.base, range.size);
    }

    // Visit every non-empty sub-range in `this \ cut` without allocating a
    // temporary output buffer.
    template <typename Fn>
        requires std::invocable<Fn&, Range>
    constexpr void for_each_difference(std::span<const Range> cut, Fn&& fn) const
        noexcept(std::is_nothrow_invocable_v<Fn&, Range>) {
        for_each_subtracted_range(span(), cut, fn);
    }

    template <std::size_t OtherCapacity, typename Fn>
        requires std::invocable<Fn&, Range>
    constexpr void for_each_difference(const RangeSet<T, OtherCapacity>& cut, Fn&& fn) const
        noexcept(std::is_nothrow_invocable_v<Fn&, Range>) {
        for_each_subtracted_range(span(), cut.span(), fn);
    }

    [[nodiscard]] constexpr std::span<const Range> span() const noexcept {
        return {m_items.data(), m_size};
    }

    [[nodiscard]] constexpr const Range* begin() const noexcept {
        return m_items.data();
    }

    [[nodiscard]] constexpr const Range* end() const noexcept {
        return m_items.data() + m_size;
    }

    [[nodiscard]] constexpr const Range& operator[] (std::size_t i) const noexcept {
        SEELE_DASSERT(i < m_size, "RangeSet: index out of range");
        return m_items[i];
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return m_size;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return m_size == 0;
    }

    [[nodiscard]] static constexpr std::size_t capacity() noexcept {
        return Capacity;
    }

    template <std::size_t OtherCapacity>
    [[nodiscard]] constexpr bool
        operator== (const RangeSet<T, OtherCapacity>& other) const noexcept {
        if(m_size != other.size()) {
            return false;
        }
        for(std::size_t i = 0; i < m_size; ++i) {
            if(m_items[i] != other[i]) {
                return false;
            }
        }
        return true;
    }

private:
    std::array<Range, Capacity> m_items{};
    std::size_t m_size = 0;
};

static_assert(std::is_trivially_destructible_v<RangeSet<std::size_t, 1>>,
              "RangeSet must be trivially destructible for static storage");
