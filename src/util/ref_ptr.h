#pragma once

// Freestanding intrusive atomic reference counting (`RefCounted<Derived>`) and
// RAII smart pointer (`RefPtr<T>`).
//
// Zero heap overhead for control blocks, lock-free RV64A atomics (no libatomic
// helpers), and trivially destructible `RefCounted` base (safe in static
// placement storage). Supports `try_retain()` so non-owning registries (such as
// `ProcessManager`) can safely promote raw pointers under a lock without racing
// against concurrent destruction.

#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>

#include "util/assert.h"

template <typename Derived>
class RefCounted {
public:
    constexpr RefCounted() noexcept = default;
    ~RefCounted() noexcept = default;

    RefCounted(const RefCounted&) = delete;
    RefCounted& operator= (const RefCounted&) = delete;
    RefCounted(RefCounted&&) = delete;
    RefCounted& operator= (RefCounted&&) = delete;

    // Increment reference count. Precondition: `ref_count() > 0`.
    void retain() noexcept {
        const uint64_t prev = m_ref_count.fetch_add(1, std::memory_order_relaxed);
        SEELE_ASSERT(prev > 0, "RefCounted::retain() with zero ref_count");
    }

    // Atomically increment reference count iff it is currently > 0. Returns
    // true if a new reference was acquired, or false if the object has already
    // reached zero references and entered destruction.
    [[nodiscard]] bool try_retain() noexcept {
        uint64_t count = m_ref_count.load(std::memory_order_relaxed);
        while(count > 0) {
            if(m_ref_count.compare_exchange_weak(count,
                                                 count + 1,
                                                 std::memory_order_acq_rel,
                                                 std::memory_order_relaxed)) {
                return true;
            }
        }
        return false;
    }

    // Decrement reference count; invokes `Derived::on_zero_refs()` when the
    // final reference drops.
    void release() noexcept {
        const uint64_t prev = m_ref_count.fetch_sub(1, std::memory_order_acq_rel);
        SEELE_ASSERT(prev > 0, "RefCounted::release() ref_count underflow");
        if(prev == 1) {
            static_cast<Derived*>(this)->on_zero_refs();
        }
    }

    [[nodiscard]] uint64_t ref_count() const noexcept {
        return m_ref_count.load(std::memory_order_acquire);
    }

protected:
    void on_zero_refs() noexcept {
        delete static_cast<Derived*>(this);
    }

private:
    static_assert(std::atomic<uint64_t>::is_always_lock_free,
                  "RefCounted atomics must not require libatomic helpers");

    std::atomic<uint64_t> m_ref_count{1};
};

// Owning RAII handle to an intrusively reference-counted object `T`.
//
// Copying calls `retain()`; moving transfers ownership without touching the
// atomic count; destroying or calling `reset()` calls `release()`.
template <typename T>
class RefPtr {
public:
    constexpr RefPtr() noexcept = default;

    constexpr RefPtr(std::nullptr_t) noexcept {}

    ~RefPtr() noexcept {
        reset();
    }

    RefPtr(const RefPtr& other) noexcept : m_ptr(other.m_ptr) {
        if(m_ptr != nullptr) {
            m_ptr->retain();
        }
    }

    RefPtr& operator= (const RefPtr& other) noexcept {
        if(this == &other) {
            return *this;
        }
        T* const next = other.m_ptr;
        if(next != nullptr) {
            next->retain();
        }
        T* const prev = m_ptr;
        m_ptr = next;
        if(prev != nullptr) {
            prev->release();
        }
        return *this;
    }

    RefPtr(RefPtr&& other) noexcept : m_ptr(other.m_ptr) {
        other.m_ptr = nullptr;
    }

    RefPtr& operator= (RefPtr&& other) noexcept {
        if(this == &other) {
            return *this;
        }
        T* const prev = m_ptr;
        m_ptr = other.m_ptr;
        other.m_ptr = nullptr;
        if(prev != nullptr) {
            prev->release();
        }
        return *this;
    }

    // Derived-to-base upcast conversions (intended for hierarchies rooted at
    // `RefCounted<Base>` with a virtual destructor on `Base`).
    template <typename U>
        requires (!std::same_as<U, T> && std::convertible_to<U*, T*>)
    RefPtr(const RefPtr<U>& other) noexcept : m_ptr(other.m_ptr) {
        if(m_ptr != nullptr) {
            m_ptr->retain();
        }
    }

    template <typename U>
        requires (!std::same_as<U, T> && std::convertible_to<U*, T*>)
    RefPtr& operator= (const RefPtr<U>& other) noexcept {
        T* const next = other.m_ptr;
        if(next != nullptr) {
            next->retain();
        }
        T* const prev = m_ptr;
        m_ptr = next;
        if(prev != nullptr) {
            prev->release();
        }
        return *this;
    }

    template <typename U>
        requires (!std::same_as<U, T> && std::convertible_to<U*, T*>)
    RefPtr(RefPtr<U>&& other) noexcept : m_ptr(other.m_ptr) {
        other.m_ptr = nullptr;
    }

    template <typename U>
        requires (!std::same_as<U, T> && std::convertible_to<U*, T*>)
    RefPtr& operator= (RefPtr<U>&& other) noexcept {
        T* const prev = m_ptr;
        m_ptr = other.m_ptr;
        other.m_ptr = nullptr;
        if(prev != nullptr) {
            prev->release();
        }
        return *this;
    }

    // Adopt an already-held reference (e.g. freshly constructed `RefCounted`
    // object with ref_count == 1, or after a successful `try_retain()`).
    [[nodiscard]] static RefPtr adopt(T* ptr) noexcept {
        return RefPtr{ptr};
    }

    // Acquire a new reference to `ptr` (no-op if nullptr).
    [[nodiscard]] static RefPtr retain(T* ptr) noexcept {
        if(ptr != nullptr) {
            ptr->retain();
        }
        return RefPtr{ptr};
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return m_ptr != nullptr;
    }

    [[nodiscard]] T* get() const noexcept {
        return m_ptr;
    }

    [[nodiscard]] T& operator* () const noexcept {
        SEELE_DASSERT(m_ptr != nullptr, "RefPtr: dereferencing null");
        return *m_ptr;
    }

    [[nodiscard]] T* operator->() const noexcept {
        SEELE_DASSERT(m_ptr != nullptr, "RefPtr: arrow on null");
        return m_ptr;
    }

    void reset() noexcept {
        if(m_ptr != nullptr) {
            T* const target = m_ptr;
            m_ptr = nullptr;
            target->release();
        }
    }

    [[nodiscard]] friend bool operator== (const RefPtr& lhs, const RefPtr& rhs) noexcept = default;

    [[nodiscard]] friend bool operator== (const RefPtr& lhs, std::nullptr_t) noexcept {
        return lhs.m_ptr == nullptr;
    }

private:
    template <typename U>
    friend class RefPtr;

    explicit RefPtr(T* ptr) noexcept : m_ptr(ptr) {}

    T* m_ptr = nullptr;
};
