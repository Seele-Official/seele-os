#pragma once

#include <cstdint>

namespace sched {

// Sleep interruptibility level requested by a blocking call site.
enum class SleepMode : uint8_t {
    Uninterruptible,  // ignores both Signal and Kill
    Killable,         // interrupted only by Kill (fatal termination)
    Interruptible,    // interrupted by both Signal and Kill
};

// Reason for interrupting a sleeping thread.
enum class InterruptKind : uint8_t {
    Signal,  // non-fatal interrupt (reserved for future signals / soft cancellation)
    Kill,    // fatal termination (Process::terminate() / future SIGKILL)
};

}  // namespace sched
