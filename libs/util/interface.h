#pragma once

// Lightweight, RTTI-free interface discovery for freestanding C++.
//
// Objects inherit `Implements<Interfaces...>` (which derives from `Queryable`
// and each listed interface) so subsystems can query capabilities through
// `interface_cast<Interface>()` without C++ RTTI or heap ownership assumptions.
//
// Design constraints:
//   - Non-owning: `~Queryable()` is protected and non-virtual; storage and
//     lifetime policies belong to each subsystem (static storage, bump arena,
//     heap, reference counting, etc.).
//   - Declared interfaces only: `Implements<Interfaces...>` matches only the
//     types explicitly listed in its parameter pack (plus `Queryable` itself),
//     not arbitrary C++ base classes of those interfaces.
//   - Single-image identity: `interface_id<T>` uses the address of an inline
//     constexpr variable, unique across translation units within one static
//     image; do not pass `InterfaceId` across independent ELF images.

#include <concepts>
#include <type_traits>

using InterfaceId = const void*;

namespace interface_detail {

// The address, not the byte's value, identifies an interface. Inline variables
// give each type one identity across translation units, with no registration
// table or static constructors.
template <typename Interface>
inline constexpr char interface_key = 0;

template <typename... Ts>
constexpr bool has_duplicate_types_v = false;

template <typename Head, typename... Tail>
constexpr bool has_duplicate_types_v<Head, Tail...> =
    (std::same_as<Head, Tail> || ...) || has_duplicate_types_v<Tail...>;

}  // namespace interface_detail

template <typename Interface>
inline constexpr InterfaceId interface_id =
    &interface_detail::interface_key<std::remove_cv_t<Interface>>;

class Queryable {
public:
    [[nodiscard]] virtual void* query_interface(InterfaceId id) noexcept = 0;
    [[nodiscard]] virtual const void* query_interface(InterfaceId id) const noexcept = 0;

protected:
    // Non-owning interface root: do not allow deletion through `Queryable*`.
    ~Queryable() = default;
};

template <typename T>
concept interface_type = std::is_class_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T> &&
                         !std::same_as<T, Queryable>;

// Declare the interfaces an object exposes. Each conversion is a real C++ base
// conversion, so multiple inheritance and nonzero interface offsets are safe.
// Querying an interface not listed here returns nullptr; this is deliberately
// interface discovery, not a replacement for arbitrary C++ RTTI casts.
template <interface_type... Interfaces>
class Implements : public Queryable, public Interfaces... {
    static_assert(!interface_detail::has_duplicate_types_v<Interfaces...>,
                  "Implements: duplicate interface types are not allowed");

public:
    [[nodiscard]] void* query_interface(InterfaceId id) noexcept final {
        if(id == interface_id<Queryable>) {
            return static_cast<Queryable*>(this);
        }
        void* result = nullptr;
        (void)((id == interface_id<Interfaces> ? (result = static_cast<Interfaces*>(this), true)
                                               : false) ||
               ...);
        return result;
    }

    [[nodiscard]] const void* query_interface(InterfaceId id) const noexcept final {
        if(id == interface_id<Queryable>) {
            return static_cast<const Queryable*>(this);
        }
        const void* result = nullptr;
        (void)((id == interface_id<Interfaces>
                    ? (result = static_cast<const Interfaces*>(this), true)
                    : false) ||
               ...);
        return result;
    }

protected:
    ~Implements() = default;
};

template <typename Interface>
    requires std::is_class_v<std::remove_const_t<Interface>> && (!std::is_volatile_v<Interface>)
[[nodiscard]] Interface* interface_cast(Queryable* object) noexcept {
    return object == nullptr
               ? nullptr
               : static_cast<Interface*>(object->query_interface(interface_id<Interface>));
}

template <typename Interface>
    requires std::is_class_v<std::remove_const_t<Interface>> && (!std::is_volatile_v<Interface>)
[[nodiscard]] const Interface* interface_cast(const Queryable* object) noexcept {
    return object == nullptr
               ? nullptr
               : static_cast<const Interface*>(object->query_interface(interface_id<Interface>));
}
