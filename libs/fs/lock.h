#pragma once

// Thin sleepable-mutex adapter backed by the target's `fs/mutex_backend.h`.
//
// Global VFS lock order:
//   Namespace::m_lock -> OpenFile::m_lock -> Filesystem internal lock
//
// Invariant: `Namespace::m_lock` must never be held while invoking any
// `Filesystem` virtual method or dropping the final `RefPtr` to a `Chan`,
// `Filesystem`, or mount node.

#include <type_traits>

#include "fs/mutex_backend.h"
#include "util/lock_guard.h"

namespace fs {

static_assert(std::is_trivially_destructible_v<FsMutex>, "FsMutex must be trivially destructible");

}  // namespace fs
