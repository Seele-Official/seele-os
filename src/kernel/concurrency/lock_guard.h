#pragma once

// Scoped RAII lock owner with tag-dispatched acquisition modes.
//
// `LockGuard guard{lock}` acquires unconditionally via `lock()`. Passing a
// compile-time mode tag (`TRY_LOCK`, `KILLABLE_LOCK`, or `INTERRUPTIBLE_LOCK`)
// attempts conditional acquisition via `try_lock()`, `lock_killable()`, or
// `lock_interruptible()`, leaving `owns_lock()` false if acquisition failed or
// was interrupted.
//
// Deliberately non-copyable and non-movable: ownership of a scoped lock cannot
// outlive the scope that acquired it. `unlock()` permits idempotent early
// release before scope exit.

#include <concepts>

struct try_lock_t {
    explicit try_lock_t() = default;
};

struct killable_lock_t {
    explicit killable_lock_t() = default;
};

struct interruptible_lock_t {
    explicit interruptible_lock_t() = default;
};

inline constexpr try_lock_t TRY_LOCK{};
inline constexpr killable_lock_t KILLABLE_LOCK{};
inline constexpr interruptible_lock_t INTERRUPTIBLE_LOCK{};

template <typename Lock>
class LockGuard {
public:
    explicit LockGuard(Lock& lock) noexcept : m_lock(&lock) {
        m_lock->lock();
    }

    LockGuard(Lock& lock, try_lock_t) noexcept
        requires requires(Lock& l) {
            { l.try_lock() } -> std::same_as<bool>;
        }
        : m_lock(lock.try_lock() ? &lock : nullptr) {}

    LockGuard(Lock& lock, killable_lock_t) noexcept
        requires requires(Lock& l) {
            { l.lock_killable() } -> std::same_as<bool>;
        }
        : m_lock(lock.lock_killable() ? &lock : nullptr) {}

    LockGuard(Lock& lock, interruptible_lock_t) noexcept
        requires requires(Lock& l) {
            { l.lock_interruptible() } -> std::same_as<bool>;
        }
        : m_lock(lock.lock_interruptible() ? &lock : nullptr) {}

    ~LockGuard() noexcept {
        unlock();
    }

    LockGuard(const LockGuard&) = delete;
    LockGuard& operator= (const LockGuard&) = delete;
    LockGuard(LockGuard&&) = delete;
    LockGuard& operator= (LockGuard&&) = delete;

    [[nodiscard]] bool owns_lock() const noexcept {
        return m_lock != nullptr;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return owns_lock();
    }

    void unlock() noexcept {
        if(m_lock != nullptr) {
            Lock* const owned = m_lock;
            m_lock = nullptr;
            owned->unlock();
        }
    }

private:
    Lock* m_lock = nullptr;
};

template <typename Lock>
LockGuard(Lock&) -> LockGuard<Lock>;

template <typename Lock>
LockGuard(Lock&, try_lock_t) -> LockGuard<Lock>;

template <typename Lock>
LockGuard(Lock&, killable_lock_t) -> LockGuard<Lock>;

template <typename Lock>
LockGuard(Lock&, interruptible_lock_t) -> LockGuard<Lock>;
