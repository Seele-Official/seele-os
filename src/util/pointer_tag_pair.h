#pragma once

// Freestanding pointer-and-tag packing utility (`PointerTagPair`) aligned with
// C++29 P3125R6.
//
// Packs a pointer and a small tag into the low-order alignment bits of the
// pointer with zero size overhead (`sizeof(PointerTagPair<...>) == sizeof(PtrT)`).
//
// - Explicit `BitsRequested` avoids evaluating `alignof(element_type)` inside
//   the class body, so incomplete pointee types are supported in self-referential
//   struct definitions (e.g., intrusive tree nodes). Alignment is checked
//   statically when constructing/updating from a complete pointer type, and
//   runtime alignment and tag range are enforced with `SEELE_ASSERT`.
// - `TagT` accepts non-cv standard unsigned integers, `bool`, and non-cv enums
//   (`enum` / `enum class`).
// - Default construction, `nullptr` construction, `tag()`, `with_tag()`,
//   `set_tag()`, `set_pointer(nullptr)`, `from_tagged()`, equality, and
//   structured bindings are `constexpr`. Non-null pointer bit packing runs at
//   runtime via `std::uintptr_t`.

#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <tuple>
#include <type_traits>
#include <utility>

#include "util/assert.h"

namespace pointer_tag_pair_detail {

// Only non-cv standard unsigned integer types (excluding `char*`, `wchar_t`,
// and `char{8,16,32}_t`), `bool`, and non-cv enums are accepted as tags.
template <typename T>
concept unsigned_integer = std::same_as<T, unsigned char> || std::same_as<T, unsigned short> ||
                           std::same_as<T, unsigned int> || std::same_as<T, unsigned long> ||
                           std::same_as<T, unsigned long long>;

template <typename T>
concept valid_tag = unsigned_integer<T> || std::same_as<T, bool> ||
                    (std::is_enum_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>);

template <typename PtrT>
concept object_pointer =
    std::is_pointer_v<PtrT> && !std::is_function_v<std::remove_pointer_t<PtrT>>;

template <typename PtrT>
    requires object_pointer<PtrT> && (!std::is_void_v<std::remove_pointer_t<PtrT>>)
[[nodiscard]] consteval unsigned default_bits() noexcept {
    return static_cast<unsigned>(std::countr_zero(alignof(std::remove_pointer_t<PtrT>)));
}

template <typename TagT, std::uintptr_t TagMask>
    requires valid_tag<TagT>
[[nodiscard]] constexpr std::uintptr_t encode_tag(TagT tag) noexcept {
    if constexpr(std::same_as<TagT, bool>) {
        const std::uintptr_t raw = tag ? std::uintptr_t{1} : std::uintptr_t{0};
        SEELE_ASSERT(raw <= TagMask, "PointerTagPair: bool tag {} exceeds mask {}", raw, TagMask);
        return raw;
    } else if constexpr(std::is_enum_v<TagT>) {
        using Underlying = std::underlying_type_t<TagT>;
        const Underlying value = static_cast<Underlying>(tag);
        if constexpr(std::is_signed_v<Underlying>) {
            SEELE_ASSERT(value >= 0,
                         "PointerTagPair: negative enum tag {}",
                         static_cast<long long>(value));
        }
        const auto unsigned_value = static_cast<std::make_unsigned_t<Underlying>>(value);
        SEELE_ASSERT(unsigned_value <= TagMask,
                     "PointerTagPair: enum tag {} exceeds mask {}",
                     static_cast<unsigned long long>(unsigned_value),
                     static_cast<unsigned long long>(TagMask));
        return static_cast<std::uintptr_t>(unsigned_value);
    } else {
        SEELE_ASSERT(tag <= TagMask,
                     "PointerTagPair: tag {} exceeds mask {}",
                     static_cast<unsigned long long>(tag),
                     static_cast<unsigned long long>(TagMask));
        return static_cast<std::uintptr_t>(tag);
    }
}

template <typename TagT>
    requires valid_tag<TagT>
[[nodiscard]] constexpr TagT decode_tag(std::uintptr_t raw) noexcept {
    if constexpr(std::same_as<TagT, bool>) {
        return raw != 0;
    } else {
        return static_cast<TagT>(raw);
    }
}

}  // namespace pointer_tag_pair_detail

template <typename PtrT,
          unsigned BitsRequested = pointer_tag_pair_detail::default_bits<PtrT>(),
          typename TagT = unsigned>
class PointerTagPair {
    static_assert(pointer_tag_pair_detail::object_pointer<PtrT>,
                  "PointerTagPair: PtrT must be an object pointer type");
    static_assert(pointer_tag_pair_detail::valid_tag<TagT>,
                  "PointerTagPair: TagT must be a non-cv unsigned integer, bool, or enum");
    static_assert(BitsRequested < std::numeric_limits<std::uintptr_t>::digits,
                  "PointerTagPair: BitsRequested must be smaller than pointer width");

public:
    using pointer_type = PtrT;
    using element_type = std::remove_pointer_t<PtrT>;
    using tag_type = TagT;

    static constexpr unsigned BITS = BitsRequested;
    static constexpr std::uintptr_t TAG_MASK =
        (BitsRequested == 0) ? std::uintptr_t{0} : ((std::uintptr_t{1} << BitsRequested) - 1);
    static constexpr std::size_t REQUIRED_ALIGNMENT = std::size_t{1} << BitsRequested;

    // Opaque representation of a tagged pointer value. It intentionally cannot
    // be dereferenced or implicitly converted to a raw pointer or integer;
    // recover the pair via `PointerTagPair::from_tagged()`.
    class TaggedPointer {
    public:
        constexpr TaggedPointer() noexcept = default;
        [[nodiscard]] constexpr bool operator== (const TaggedPointer&) const noexcept = default;

    private:
        friend class PointerTagPair;

        explicit constexpr TaggedPointer(std::uintptr_t raw) noexcept : m_raw(raw) {}

        std::uintptr_t m_raw = 0;
    };

    using tagged_pointer_type = TaggedPointer;

    // Default state: null pointer paired with zero-initialized tag.
    constexpr PointerTagPair() noexcept = default;

    constexpr PointerTagPair(std::nullptr_t, TagT tag = TagT{}) noexcept :
        m_raw(pointer_tag_pair_detail::encode_tag<TagT, TAG_MASK>(tag)) {}

    template <typename U>
        requires (!std::is_void_v<U> && std::convertible_to<U*, PtrT>)
    PointerTagPair(U* ptr, TagT tag = TagT{}) noexcept :
        m_raw(pack_checked(static_cast<PtrT>(ptr), tag)) {
        static_assert(alignof(U) >= REQUIRED_ALIGNMENT,
                      "PointerTagPair: pointee alignment is insufficient for requested tag bits");
    }

    // Construct from a pointer guaranteed by the caller to satisfy
    // `PromisedAlignment` (e.g., `std::byte*` or `void*` from an aligned arena).
    template <std::size_t PromisedAlignment>
    [[nodiscard]] static PointerTagPair from_overaligned(PtrT ptr, TagT tag = TagT{}) noexcept {
        static_assert(std::has_single_bit(PromisedAlignment),
                      "PointerTagPair: PromisedAlignment must be a power of two");
        static_assert(PromisedAlignment >= REQUIRED_ALIGNMENT,
                      "PointerTagPair: PromisedAlignment is smaller than REQUIRED_ALIGNMENT");

        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(ptr);
        SEELE_ASSERT((addr & (static_cast<std::uintptr_t>(PromisedAlignment) - 1)) == 0,
                     "PointerTagPair: pointer 0x{:x} is not aligned to {} bytes",
                     addr,
                     PromisedAlignment);
        const std::uintptr_t raw_tag = pointer_tag_pair_detail::encode_tag<TagT, TAG_MASK>(tag);
        return from_raw(addr | raw_tag);
    }

    [[nodiscard]] static constexpr PointerTagPair from_tagged(tagged_pointer_type tagged) noexcept {
        return from_raw(tagged.m_raw);
    }

    [[nodiscard]] constexpr pointer_type pointer() const noexcept {
        const std::uintptr_t ptr_bits = m_raw & ~TAG_MASK;
        if(ptr_bits == 0) {
            return nullptr;
        }
        return reinterpret_cast<PtrT>(ptr_bits);
    }

    [[nodiscard]] constexpr tag_type tag() const noexcept {
        return pointer_tag_pair_detail::decode_tag<TagT>(m_raw & TAG_MASK);
    }

    [[nodiscard]] constexpr tagged_pointer_type tagged_pointer() const noexcept {
        return TaggedPointer{m_raw};
    }

    // Pure functional updaters returning a modified copy.
    [[nodiscard]] constexpr PointerTagPair with_pointer(std::nullptr_t) const noexcept {
        return from_raw(m_raw & TAG_MASK);
    }

    [[nodiscard]] PointerTagPair with_pointer(PtrT ptr) const noexcept {
        if constexpr(!std::is_void_v<element_type>) {
            static_assert(
                alignof(element_type) >= REQUIRED_ALIGNMENT,
                "PointerTagPair: pointee alignment is insufficient for requested tag bits");
        }
        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(ptr);
        SEELE_ASSERT((addr & TAG_MASK) == 0,
                     "PointerTagPair: pointer 0x{:x} has non-zero tag bits (mask=0x{:x})",
                     addr,
                     TAG_MASK);
        return from_raw(addr | (m_raw & TAG_MASK));
    }

    [[nodiscard]] constexpr PointerTagPair with_tag(TagT tag) const noexcept {
        const std::uintptr_t raw_tag = pointer_tag_pair_detail::encode_tag<TagT, TAG_MASK>(tag);
        return from_raw((m_raw & ~TAG_MASK) | raw_tag);
    }

    // In-place mutators.
    constexpr void set_pointer(std::nullptr_t) noexcept {
        m_raw &= TAG_MASK;
    }

    void set_pointer(PtrT ptr) noexcept {
        *this = with_pointer(ptr);
    }

    constexpr void set_tag(TagT tag) noexcept {
        const std::uintptr_t raw_tag = pointer_tag_pair_detail::encode_tag<TagT, TAG_MASK>(tag);
        m_raw = (m_raw & ~TAG_MASK) | raw_tag;
    }

    [[nodiscard]] constexpr bool operator== (const PointerTagPair&) const noexcept = default;

    template <std::size_t I>
    [[nodiscard]] constexpr decltype(auto) get() const noexcept {
        static_assert(I < 2, "PointerTagPair: tuple index out of range");
        if constexpr(I == 0) {
            return pointer();
        } else {
            return tag();
        }
    }

private:
    struct raw_tag_init {};

    constexpr PointerTagPair(raw_tag_init, std::uintptr_t raw) noexcept : m_raw(raw) {}

    [[nodiscard]] static constexpr PointerTagPair from_raw(std::uintptr_t raw) noexcept {
        return PointerTagPair{raw_tag_init{}, raw};
    }

    [[nodiscard]] static std::uintptr_t pack_checked(PtrT ptr, TagT tag) noexcept {
        const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(ptr);
        SEELE_ASSERT((addr & TAG_MASK) == 0,
                     "PointerTagPair: pointer 0x{:x} has non-zero tag bits (mask=0x{:x})",
                     addr,
                     TAG_MASK);
        const std::uintptr_t raw_tag = pointer_tag_pair_detail::encode_tag<TagT, TAG_MASK>(tag);
        return addr | raw_tag;
    }

    std::uintptr_t m_raw = 0;
};

namespace std {

template <typename PtrT, unsigned BitsRequested, typename TagT>
struct tuple_size<PointerTagPair<PtrT, BitsRequested, TagT>> : integral_constant<size_t, 2> {};

template <typename PtrT, unsigned BitsRequested, typename TagT>
struct tuple_element<0, PointerTagPair<PtrT, BitsRequested, TagT>> {
    using type = PtrT;
};

template <typename PtrT, unsigned BitsRequested, typename TagT>
struct tuple_element<1, PointerTagPair<PtrT, BitsRequested, TagT>> {
    using type = TagT;
};

}  // namespace std
