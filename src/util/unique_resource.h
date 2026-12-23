#pragma once

// Freestanding exclusive RAII owner for non-pointer handles and resources
// (`UniqueResource<T, Deleter, Invalid = T{}>`).
//
// Two storage modes:
//   - Sentinel mode (default): compares `m_resource` against compile-time
//     constant `Invalid` (defaults to `T{}`). Zero overhead for stateless
//     deleters via `[[no_unique_address]]` (`sizeof == sizeof(T)`).
//   - Optional-backed mode (`Invalid = NO_SENTINEL`): wraps `std::optional<T>`
//     for handles without a spare sentinel value or non-default-constructible /
//     non-structural resource types.
//
// Move-only, `constexpr`-friendly, and free of exceptions, RTTI, or host
// runtime dependencies. `reset()` always updates the stored handle before
// invoking `Deleter` so re-entrant observers never see a stale handle.

#include <concepts>
#include <optional>
#include <type_traits>
#include <utility>

#include "util/assert.h"

// Tag opting `UniqueResource` into `std::optional<T>`-backed engagement
// tracking instead of a sentinel value.
struct no_sentinel_t {
    explicit no_sentinel_t() = default;
};

inline constexpr no_sentinel_t NO_SENTINEL{};

namespace unique_resource_detail {

template <typename D>
concept default_constructible_deleter = std::is_default_constructible_v<D> && !std::is_pointer_v<D>;

template <typename D>
using lvalue_deleter_arg = std::conditional_t<std::is_reference_v<D>, D, const D&>;

template <typename D>
using rvalue_deleter_arg = std::remove_reference_t<D>&&;

template <typename D>
concept move_assignable_deleter =
    (std::is_reference_v<D> && std::is_copy_assignable_v<std::remove_reference_t<D>>) ||
    (!std::is_reference_v<D> && std::is_move_assignable_v<D>);

}  // namespace unique_resource_detail

template <typename T, typename Deleter, auto Invalid = T{}>
    requires (std::same_as<decltype(Invalid), T> || std::same_as<decltype(Invalid), no_sentinel_t>)
class UniqueResource {
public:
    using resource_type = T;
    using deleter_type = Deleter;
    static constexpr bool HAS_SENTINEL = true;
    static constexpr T INVALID_VALUE = Invalid;

    constexpr UniqueResource() noexcept
        requires unique_resource_detail::default_constructible_deleter<Deleter>
        : m_deleter{} {}

    constexpr explicit UniqueResource(T resource) noexcept
        requires unique_resource_detail::default_constructible_deleter<Deleter>
        : m_resource(std::move(resource)), m_deleter{} {}

    constexpr UniqueResource(T resource,
                             unique_resource_detail::lvalue_deleter_arg<Deleter> deleter) noexcept
        requires std::is_constructible_v<Deleter,
                                         unique_resource_detail::lvalue_deleter_arg<Deleter>>
        : m_resource(std::move(resource)), m_deleter(deleter) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniqueResource: null function pointer deleter");
        }
    }

    constexpr UniqueResource(T resource,
                             unique_resource_detail::rvalue_deleter_arg<Deleter> deleter) noexcept
        requires (!std::is_reference_v<Deleter> && std::is_move_constructible_v<Deleter>)
        : m_resource(std::move(resource)), m_deleter(std::move(deleter)) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniqueResource: null function pointer deleter");
        }
    }

    // Reject binding an rvalue deleter to an lvalue-reference deleter type.
    UniqueResource(T resource, unique_resource_detail::rvalue_deleter_arg<Deleter> deleter)
        requires std::is_lvalue_reference_v<Deleter>
    = delete;

    constexpr UniqueResource(UniqueResource&& other) noexcept
        requires std::is_move_constructible_v<Deleter>
        : m_resource(other.release()), m_deleter(std::forward<Deleter>(other.m_deleter)) {}

    UniqueResource(const UniqueResource&) = delete;
    UniqueResource& operator= (const UniqueResource&) = delete;

    constexpr ~UniqueResource() noexcept {
        reset();
    }

    constexpr UniqueResource& operator= (UniqueResource&& other) noexcept
        requires unique_resource_detail::move_assignable_deleter<Deleter>
    {
        if(this != &other) {
            // Release the previous handle with its original deleter before
            // replacing `m_deleter`.
            reset(other.release());
            m_deleter = std::forward<Deleter>(other.m_deleter);
        }
        return *this;
    }

    [[nodiscard]] constexpr const T& get() const noexcept {
        return m_resource;
    }

    [[nodiscard]] constexpr Deleter& get_deleter() noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr const Deleter& get_deleter() const noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return m_resource != Invalid;
    }

    [[nodiscard]] constexpr T release() noexcept {
        return std::exchange(m_resource, Invalid);
    }

    constexpr void reset() noexcept {
        reset(Invalid);
    }

    constexpr void reset(T next) noexcept {
        T old = std::exchange(m_resource, std::move(next));
        if(old != Invalid) {
            m_deleter(std::move(old));
        }
    }

    constexpr void swap(UniqueResource& other) noexcept
        requires std::is_swappable_v<Deleter>
    {
        using std::swap;
        swap(m_resource, other.m_resource);
        swap(m_deleter, other.m_deleter);
    }

    friend constexpr void swap(UniqueResource& lhs, UniqueResource& rhs) noexcept
        requires std::is_swappable_v<Deleter>
    {
        lhs.swap(rhs);
    }

    [[nodiscard]] friend constexpr bool operator== (const UniqueResource& lhs,
                                                    const UniqueResource& rhs) noexcept {
        return lhs.m_resource == rhs.m_resource;
    }

private:
    T m_resource = Invalid;
    [[no_unique_address]] Deleter m_deleter;
};

template <typename T, typename Deleter>
class UniqueResource<T, Deleter, NO_SENTINEL> {
public:
    using resource_type = T;
    using deleter_type = Deleter;
    static constexpr bool HAS_SENTINEL = false;

    constexpr UniqueResource() noexcept
        requires unique_resource_detail::default_constructible_deleter<Deleter>
        : m_deleter{} {}

    constexpr explicit UniqueResource(T resource) noexcept
        requires unique_resource_detail::default_constructible_deleter<Deleter>
        : m_resource(std::move(resource)), m_deleter{} {}

    constexpr UniqueResource(T resource,
                             unique_resource_detail::lvalue_deleter_arg<Deleter> deleter) noexcept
        requires std::is_constructible_v<Deleter,
                                         unique_resource_detail::lvalue_deleter_arg<Deleter>>
        : m_resource(std::move(resource)), m_deleter(deleter) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniqueResource: null function pointer deleter");
        }
    }

    constexpr UniqueResource(T resource,
                             unique_resource_detail::rvalue_deleter_arg<Deleter> deleter) noexcept
        requires (!std::is_reference_v<Deleter> && std::is_move_constructible_v<Deleter>)
        : m_resource(std::move(resource)), m_deleter(std::move(deleter)) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniqueResource: null function pointer deleter");
        }
    }

    UniqueResource(T resource, unique_resource_detail::rvalue_deleter_arg<Deleter> deleter)
        requires std::is_lvalue_reference_v<Deleter>
    = delete;

    constexpr UniqueResource(UniqueResource&& other) noexcept
        requires std::is_move_constructible_v<Deleter>
        :
        m_resource(std::move(other.m_resource)), m_deleter(std::forward<Deleter>(other.m_deleter)) {
        // Moving `std::optional` leaves the source engaged; explicitly disarm
        // `other` so its destructor does not double-release the handle.
        other.m_resource.reset();
    }

    UniqueResource(const UniqueResource&) = delete;
    UniqueResource& operator= (const UniqueResource&) = delete;

    constexpr ~UniqueResource() noexcept {
        reset();
    }

    constexpr UniqueResource& operator= (UniqueResource&& other) noexcept
        requires unique_resource_detail::move_assignable_deleter<Deleter>
    {
        if(this != &other) {
            reset();
            if(other.m_resource.has_value()) {
                m_resource.emplace(std::move(*other.m_resource));
                other.m_resource.reset();
            }
            m_deleter = std::forward<Deleter>(other.m_deleter);
        }
        return *this;
    }

    [[nodiscard]] constexpr const T& get() const noexcept {
        SEELE_DASSERT(m_resource.has_value(), "UniqueResource: get() on empty resource");
        return *m_resource;
    }

    [[nodiscard]] constexpr Deleter& get_deleter() noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr const Deleter& get_deleter() const noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return m_resource.has_value();
    }

    [[nodiscard]] constexpr T release() noexcept {
        SEELE_DASSERT(m_resource.has_value(), "UniqueResource: release() on empty resource");
        T out = std::move(*m_resource);
        m_resource.reset();
        return out;
    }

    constexpr void reset() noexcept {
        if(m_resource.has_value()) {
            T old = std::move(*m_resource);
            m_resource.reset();
            m_deleter(std::move(old));
        }
    }

    constexpr void reset(T next) noexcept {
        std::optional<T> old = std::move(m_resource);
        m_resource.emplace(std::move(next));
        if(old.has_value()) {
            m_deleter(std::move(*old));
        }
    }

    constexpr void swap(UniqueResource& other) noexcept
        requires std::is_swappable_v<Deleter>
    {
        using std::swap;
        swap(m_resource, other.m_resource);
        swap(m_deleter, other.m_deleter);
    }

    friend constexpr void swap(UniqueResource& lhs, UniqueResource& rhs) noexcept
        requires std::is_swappable_v<Deleter>
    {
        lhs.swap(rhs);
    }

    [[nodiscard]] friend constexpr bool operator== (const UniqueResource& lhs,
                                                    const UniqueResource& rhs) noexcept
        requires std::equality_comparable<T>
    {
        return lhs.m_resource == rhs.m_resource;
    }

private:
    std::optional<T> m_resource{};
    [[no_unique_address]] Deleter m_deleter;
};

template <typename T, typename Deleter>
[[nodiscard]] constexpr UniqueResource<T, std::decay_t<Deleter>, T{}>
    make_unique_resource(T resource, Deleter&& deleter) noexcept {
    return UniqueResource<T, std::decay_t<Deleter>, T{}>{
        std::move(resource),
        std::forward<Deleter>(deleter),
    };
}

template <auto Invalid, typename T, typename Deleter>
[[nodiscard]] constexpr UniqueResource<T, std::decay_t<Deleter>, Invalid>
    make_unique_resource(T resource, Deleter&& deleter) noexcept {
    return UniqueResource<T, std::decay_t<Deleter>, Invalid>{
        std::move(resource),
        std::forward<Deleter>(deleter),
    };
}
