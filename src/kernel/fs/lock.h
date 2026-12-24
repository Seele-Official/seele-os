#pragma once

// Thin sleepable-mutex adapter shared between host tests and the RV64GC kernel.
//
// Global VFS lock order:
//   Namespace::m_lock -> OpenFile::m_lock -> Filesystem internal lock
//
// Invariant: `Namespace::m_lock` must never be held while invoking any
// `Filesystem` virtual method or dropping the final `RefPtr` to a `Chan`,
// `Filesystem`, or mount node.

#include "concurrency/lock_guard.h"

#ifdef SEELE_HOST
#include <mutex>

namespace fs {

class FsMutex {
public:
    FsMutex() noexcept = default;
    ~FsMutex() noexcept = default;

    FsMutex(const FsMutex&) = delete;
    FsMutex& operator= (const FsMutex&) = delete;
    FsMutex(FsMutex&&) = delete;
    FsMutex& operator= (FsMutex&&) = delete;

    void lock() noexcept {
        m_mutex.lock();
    }

    [[nodiscard]] bool try_lock() noexcept {
        return m_mutex.try_lock();
    }

    void unlock() noexcept {
        m_mutex.unlock();
    }

private:
    std::mutex m_mutex{};
};

}  // namespace fs
#else
#include "concurrency/mutex.h"

namespace fs {

using FsMutex = ::Mutex;

}  // namespace fs
#endif
