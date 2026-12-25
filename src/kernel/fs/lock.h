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
#include <type_traits>

namespace fs {

using FsMutex = std::mutex;

static_assert(std::is_trivially_destructible_v<FsMutex>, "FsMutex must be trivially destructible");

}  // namespace fs
#else
#include <type_traits>

#include "concurrency/mutex.h"

namespace fs {

using FsMutex = ::Mutex;

static_assert(std::is_trivially_destructible_v<FsMutex>, "FsMutex must be trivially destructible");

}  // namespace fs
#endif
