#pragma once

// Freestanding exclusive-ownership RAII smart pointer (`UniquePtr<T, Deleter>`)
// and array specialization (`UniquePtr<T[], Deleter>`).
//
// Zero size overhead for stateless deleters via `[[no_unique_address]]`
// (`sizeof(UniquePtr<T>) == sizeof(T*)`), `constexpr`-friendly, and free of
// exceptions, RTTI, or host runtime dependencies. Supports custom deleters
// (stateless, stateful, function pointer, and lvalue reference), polymorphic
// derived-to-base moves, and both panicking (`make_unique`) and nothrow
// (`try_make_unique`) factory helpers.

#include <concepts>
#include <cstddef>
#include <new>
#include <type_traits>
#include <utility>

#include "util/assert.h"

namespace unique_ptr_detail {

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

template <typename Target, typename Source>
concept convertible_deleter =
    (std::is_reference_v<Target> && std::is_same_v<Source, Target>) ||
    (!std::is_reference_v<Target> && std::is_convertible_v<Source, Target>);

template <typename U, typename T>
concept array_pointer_convertible =
    std::is_same_v<U, T> || (std::is_same_v<std::remove_cv_t<U>, std::remove_cv_t<T>> &&
                             std::is_convertible_v<U (*)[], T (*)[]>);

}  // namespace unique_ptr_detail

// Default deleter invoking `delete ptr`.
template <typename T>
struct DefaultDelete {
    constexpr DefaultDelete() noexcept = default;

    template <typename U>
        requires std::is_convertible_v<U*, T*>
    constexpr DefaultDelete(const DefaultDelete<U>&) noexcept {}

    constexpr void operator() (T* ptr) const noexcept {
        static_assert(!std::is_void_v<T>, "DefaultDelete: cannot delete pointer to void");
        static_assert(sizeof(T) > 0, "DefaultDelete: cannot delete pointer to incomplete type");
        delete ptr;
    }
};

// Default array deleter invoking `delete[] ptr`. Allows qualification
// conversions (e.g. `int[]` -> `const int[]`) while rejecting `Derived[]` ->
// `Base[]`.
template <typename T>
struct DefaultDelete<T[]> {
    constexpr DefaultDelete() noexcept = default;

    template <typename U>
        requires std::is_convertible_v<U (*)[], T (*)[]>
    constexpr DefaultDelete(const DefaultDelete<U[]>&) noexcept {}

    template <typename U>
        requires std::is_convertible_v<U (*)[], T (*)[]>
    constexpr void operator() (U* ptr) const noexcept {
        static_assert(sizeof(U) > 0,
                      "DefaultDelete<T[]>: cannot delete pointer to incomplete type");
        delete[] ptr;
    }
};

template <typename T, typename Deleter = DefaultDelete<T>>
class UniquePtr {
public:
    using element_type = T;
    using pointer = T*;
    using deleter_type = Deleter;

    constexpr UniquePtr() noexcept
        requires unique_ptr_detail::default_constructible_deleter<Deleter>
        : m_deleter{} {}

    constexpr UniquePtr(std::nullptr_t) noexcept
        requires unique_ptr_detail::default_constructible_deleter<Deleter>
        : m_deleter{} {}

    constexpr explicit UniquePtr(T* ptr) noexcept
        requires unique_ptr_detail::default_constructible_deleter<Deleter>
        : m_ptr(ptr), m_deleter{} {}

    constexpr UniquePtr(T* ptr, unique_ptr_detail::lvalue_deleter_arg<Deleter> deleter) noexcept
        requires std::is_constructible_v<Deleter, unique_ptr_detail::lvalue_deleter_arg<Deleter>>
        : m_ptr(ptr), m_deleter(deleter) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniquePtr: null function pointer deleter");
        }
    }

    constexpr UniquePtr(T* ptr, unique_ptr_detail::rvalue_deleter_arg<Deleter> deleter) noexcept
        requires (!std::is_reference_v<Deleter> && std::is_move_constructible_v<Deleter>)
        : m_ptr(ptr), m_deleter(std::move(deleter)) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniquePtr: null function pointer deleter");
        }
    }

    // Reject binding an rvalue deleter to an lvalue-reference deleter type.
    UniquePtr(T* ptr, unique_ptr_detail::rvalue_deleter_arg<Deleter> deleter)
        requires std::is_lvalue_reference_v<Deleter>
    = delete;

    constexpr UniquePtr(UniquePtr&& other) noexcept
        requires std::is_move_constructible_v<Deleter>
        : m_ptr(other.release()), m_deleter(std::forward<Deleter>(other.m_deleter)) {}

    template <typename U, typename E>
        requires (!std::is_array_v<U> && std::is_convertible_v<U*, T*> &&
                  (!std::is_same_v<U, T> || !std::is_same_v<E, Deleter>) &&
                  unique_ptr_detail::convertible_deleter<Deleter, E>)
    constexpr UniquePtr(UniquePtr<U, E>&& other) noexcept :
        m_ptr(other.release()), m_deleter(std::forward<E>(other.get_deleter())) {}

    UniquePtr(const UniquePtr&) = delete;
    UniquePtr& operator= (const UniquePtr&) = delete;

    constexpr ~UniquePtr() noexcept {
        reset();
    }

    constexpr UniquePtr& operator= (std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    constexpr UniquePtr& operator= (UniquePtr&& other) noexcept
        requires unique_ptr_detail::move_assignable_deleter<Deleter>
    {
        if(this != &other) {
            // Destroy the previous object with its original deleter before
            // replacing `m_deleter`.
            reset(other.release());
            m_deleter = std::forward<Deleter>(other.m_deleter);
        }
        return *this;
    }

    template <typename U, typename E>
        requires (!std::is_array_v<U> && std::is_convertible_v<U*, T*> &&
                  (!std::is_same_v<U, T> || !std::is_same_v<E, Deleter>) &&
                  std::is_assignable_v<Deleter&, E &&>)
    constexpr UniquePtr& operator= (UniquePtr<U, E>&& other) noexcept {
        reset(other.release());
        m_deleter = std::forward<E>(other.get_deleter());
        return *this;
    }

    [[nodiscard]] constexpr T* get() const noexcept {
        return m_ptr;
    }

    [[nodiscard]] constexpr Deleter& get_deleter() noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr const Deleter& get_deleter() const noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return m_ptr != nullptr;
    }

    [[nodiscard]] constexpr std::add_lvalue_reference_t<T> operator* () const noexcept
        requires (!std::is_void_v<T>)
    {
        SEELE_DASSERT(m_ptr != nullptr, "UniquePtr: dereferencing null");
        return *m_ptr;
    }

    [[nodiscard]] constexpr T* operator->() const noexcept
        requires (!std::is_void_v<T>)
    {
        SEELE_DASSERT(m_ptr != nullptr, "UniquePtr: arrow on null");
        return m_ptr;
    }

    [[nodiscard]] constexpr T* release() noexcept {
        return std::exchange(m_ptr, nullptr);
    }

    constexpr void reset(T* next = nullptr) noexcept {
        // Update `m_ptr` before invoking the deleter so re-entrant observers
        // never see a dangling pointer.
        T* const old = std::exchange(m_ptr, next);
        if(old != nullptr) {
            m_deleter(old);
        }
    }

    constexpr void swap(UniquePtr& other) noexcept
        requires std::is_swappable_v<Deleter>
    {
        using std::swap;
        swap(m_ptr, other.m_ptr);
        swap(m_deleter, other.m_deleter);
    }

    friend constexpr void swap(UniquePtr& lhs, UniquePtr& rhs) noexcept
        requires std::is_swappable_v<Deleter>
    {
        lhs.swap(rhs);
    }

private:
    T* m_ptr = nullptr;
    [[no_unique_address]] Deleter m_deleter;
};

template <typename T, typename Deleter>
class UniquePtr<T[], Deleter> {
public:
    using element_type = T;
    using pointer = T*;
    using deleter_type = Deleter;

    constexpr UniquePtr() noexcept
        requires unique_ptr_detail::default_constructible_deleter<Deleter>
        : m_deleter{} {}

    constexpr UniquePtr(std::nullptr_t) noexcept
        requires unique_ptr_detail::default_constructible_deleter<Deleter>
        : m_deleter{} {}

    template <typename U>
        requires (unique_ptr_detail::default_constructible_deleter<Deleter> &&
                  unique_ptr_detail::array_pointer_convertible<U, T>)
    constexpr explicit UniquePtr(U* ptr) noexcept : m_ptr(ptr), m_deleter{} {}

    template <typename U>
        requires (unique_ptr_detail::array_pointer_convertible<U, T> &&
                  std::is_constructible_v<Deleter, unique_ptr_detail::lvalue_deleter_arg<Deleter>>)
    constexpr UniquePtr(U* ptr, unique_ptr_detail::lvalue_deleter_arg<Deleter> deleter) noexcept :
        m_ptr(ptr), m_deleter(deleter) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniquePtr: null function pointer deleter");
        }
    }

    template <typename U>
        requires (unique_ptr_detail::array_pointer_convertible<U, T> &&
                  !std::is_reference_v<Deleter> && std::is_move_constructible_v<Deleter>)
    constexpr UniquePtr(U* ptr, unique_ptr_detail::rvalue_deleter_arg<Deleter> deleter) noexcept :
        m_ptr(ptr), m_deleter(std::move(deleter)) {
        if constexpr(std::is_pointer_v<Deleter>) {
            SEELE_DASSERT(m_deleter != nullptr, "UniquePtr: null function pointer deleter");
        }
    }

    template <typename U>
        requires (unique_ptr_detail::array_pointer_convertible<U, T> &&
                  std::is_lvalue_reference_v<Deleter>)
    UniquePtr(U* ptr, unique_ptr_detail::rvalue_deleter_arg<Deleter> deleter) = delete;

    constexpr UniquePtr(UniquePtr&& other) noexcept
        requires std::is_move_constructible_v<Deleter>
        : m_ptr(other.release()), m_deleter(std::forward<Deleter>(other.m_deleter)) {}

    template <typename U, typename E>
        requires (std::is_convertible_v<U (*)[], T (*)[]> &&
                  (!std::is_same_v<U, T> || !std::is_same_v<E, Deleter>) &&
                  unique_ptr_detail::convertible_deleter<Deleter, E>)
    constexpr UniquePtr(UniquePtr<U[], E>&& other) noexcept :
        m_ptr(other.release()), m_deleter(std::forward<E>(other.get_deleter())) {}

    UniquePtr(const UniquePtr&) = delete;
    UniquePtr& operator= (const UniquePtr&) = delete;

    constexpr ~UniquePtr() noexcept {
        reset();
    }

    constexpr UniquePtr& operator= (std::nullptr_t) noexcept {
        reset();
        return *this;
    }

    constexpr UniquePtr& operator= (UniquePtr&& other) noexcept
        requires unique_ptr_detail::move_assignable_deleter<Deleter>
    {
        if(this != &other) {
            reset(other.release());
            m_deleter = std::forward<Deleter>(other.m_deleter);
        }
        return *this;
    }

    template <typename U, typename E>
        requires (std::is_convertible_v<U (*)[], T (*)[]> &&
                  (!std::is_same_v<U, T> || !std::is_same_v<E, Deleter>) &&
                  std::is_assignable_v<Deleter&, E &&>)
    constexpr UniquePtr& operator= (UniquePtr<U[], E>&& other) noexcept {
        reset(other.release());
        m_deleter = std::forward<E>(other.get_deleter());
        return *this;
    }

    [[nodiscard]] constexpr T* get() const noexcept {
        return m_ptr;
    }

    [[nodiscard]] constexpr Deleter& get_deleter() noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr const Deleter& get_deleter() const noexcept {
        return m_deleter;
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return m_ptr != nullptr;
    }

    [[nodiscard]] constexpr T& operator[] (size_t index) const noexcept {
        SEELE_DASSERT(m_ptr != nullptr, "UniquePtr: indexing null");
        return m_ptr[index];
    }

    [[nodiscard]] constexpr T* release() noexcept {
        return std::exchange(m_ptr, nullptr);
    }

    template <typename U>
        requires unique_ptr_detail::array_pointer_convertible<U, T>
    constexpr void reset(U* next) noexcept {
        T* const old = std::exchange(m_ptr, next);
        if(old != nullptr) {
            m_deleter(old);
        }
    }

    constexpr void reset(std::nullptr_t = nullptr) noexcept {
        T* const old = std::exchange(m_ptr, nullptr);
        if(old != nullptr) {
            m_deleter(old);
        }
    }

    constexpr void swap(UniquePtr& other) noexcept
        requires std::is_swappable_v<Deleter>
    {
        using std::swap;
        swap(m_ptr, other.m_ptr);
        swap(m_deleter, other.m_deleter);
    }

    friend constexpr void swap(UniquePtr& lhs, UniquePtr& rhs) noexcept
        requires std::is_swappable_v<Deleter>
    {
        lhs.swap(rhs);
    }

private:
    T* m_ptr = nullptr;
    [[no_unique_address]] Deleter m_deleter;
};

template <typename T1, typename D1, typename T2, typename D2>
[[nodiscard]] constexpr bool operator== (const UniquePtr<T1, D1>& lhs,
                                         const UniquePtr<T2, D2>& rhs) noexcept {
    return lhs.get() == rhs.get();
}

template <typename T, typename D>
[[nodiscard]] constexpr bool operator== (const UniquePtr<T, D>& lhs, std::nullptr_t) noexcept {
    return lhs.get() == nullptr;
}

template <typename T, typename... Args>
    requires (!std::is_array_v<T>)
[[nodiscard]] constexpr UniquePtr<T> make_unique(Args&&... args) {
    return UniquePtr<T>{new T(std::forward<Args>(args)...)};
}

template <typename T>
    requires std::is_unbounded_array_v<T>
[[nodiscard]] constexpr UniquePtr<T> make_unique(size_t count) {
    return UniquePtr<T>{new std::remove_extent_t<T>[count]()};
}

template <typename T, typename... Args>
    requires std::is_bounded_array_v<T>
void make_unique(Args&&...) = delete;

template <typename T, typename... Args>
    requires (!std::is_array_v<T>)
[[nodiscard]] constexpr UniquePtr<T> try_make_unique(Args&&... args) noexcept {
    return UniquePtr<T>{new (std::nothrow) T(std::forward<Args>(args)...)};
}

template <typename T>
    requires std::is_unbounded_array_v<T>
[[nodiscard]] constexpr UniquePtr<T> try_make_unique(size_t count) noexcept {
    return UniquePtr<T>{new (std::nothrow) std::remove_extent_t<T>[count]()};
}

template <typename T, typename... Args>
    requires std::is_bounded_array_v<T>
void try_make_unique(Args&&...) = delete;
