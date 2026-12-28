#pragma once

// Per-hart supervisor timer programming, using Sstc (stimecmp) when available
// and falling back to the SBI TIME extension otherwise.

#include <cstdint>

namespace timer {

constexpr uint64_t TICK_INTERVAL = 1'000'000;

// Select the timer backend. Must be called once on the boot hart before
// secondary harts are started or timers are armed.
void init(bool has_sstc) noexcept;

[[nodiscard]] bool using_sstc() noexcept;

// Program the calling hart's next timer interrupt `ticks` cycles from now.
void arm_next(uint64_t ticks = TICK_INTERVAL) noexcept;

}  // namespace timer
