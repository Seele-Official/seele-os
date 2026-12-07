#pragma once

// RAII owner for a lock.
//
// LockGuard acquires in its constructor and releases in its destructor, so
// every early return and every error path leaves the critical section. It is
// deliberately non-copyable and non-movable: ownership of a scoped lock cannot
// outlive the scope that acquired it.
//
// The interface is generic: it only requires lock()/unlock(). The lock's lock()
// must be noexcept; Spinlock's lock() also disables interrupts and nests
// safely.
template <typename Lock>
class LockGuard {
public:
    explicit LockGuard(Lock& lock) noexcept : m_lock(lock) {
        m_lock.lock();
    }

    ~LockGuard() noexcept {
        m_lock.unlock();
    }

    LockGuard(const LockGuard&) = delete;
    LockGuard& operator= (const LockGuard&) = delete;
    LockGuard(LockGuard&&) = delete;
    LockGuard& operator= (LockGuard&&) = delete;

private:
    Lock& m_lock;
};

// Scoped conditional RAII owner for a lock supporting try_lock() /
// lock_killable() / lock_interruptible() (e.g., Mutex).
//
// Uses guaranteed prvalue copy elision in its static factories so it stays
// non-copyable and non-movable while allowing clean early-return checks.
template <typename Lock>
class UniqueLock {
public:
    constexpr UniqueLock() noexcept = default;

    ~UniqueLock() noexcept {
        unlock();
    }

    UniqueLock(const UniqueLock&) = delete;
    UniqueLock& operator= (const UniqueLock&) = delete;
    UniqueLock(UniqueLock&&) = delete;
    UniqueLock& operator= (UniqueLock&&) = delete;

    [[nodiscard]] static UniqueLock try_lock(Lock& lock) noexcept {
        if(lock.try_lock()) {
            return UniqueLock{&lock};
        }
        return UniqueLock{};
    }

    [[nodiscard]] static UniqueLock lock_killable(Lock& lock) noexcept {
        if(lock.lock_killable()) {
            return UniqueLock{&lock};
        }
        return UniqueLock{};
    }

    [[nodiscard]] static UniqueLock lock_interruptible(Lock& lock) noexcept {
        if(lock.lock_interruptible()) {
            return UniqueLock{&lock};
        }
        return UniqueLock{};
    }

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
    explicit constexpr UniqueLock(Lock* lock) noexcept : m_lock(lock) {}

    Lock* m_lock = nullptr;
};
