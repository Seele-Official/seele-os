#pragma once

// Per-hart supervisor timer programming, using Sstc (stimecmp) when available
// and falling back to the SBI TIME extension otherwise.

#include <cstdint>

namespace timer {

constexpr uint64_t TICK_INTERVAL = 1'000'000;

// Select the timer backend and record the hardware counter frequency in Hz.
// Must be called once on the boot hart before secondary harts are started or
// timers are armed.
void init(bool has_sstc, uint64_t timebase_frequency) noexcept;

[[nodiscard]] bool using_sstc() noexcept;

// Hardware `time` CSR frequency in Hz recorded by `init()` (0 if absent from
// firmware).
[[nodiscard]] uint64_t frequency() noexcept;

// Program the calling hart's next timer interrupt `ticks` cycles from now.
void arm_next(uint64_t ticks = TICK_INTERVAL) noexcept;

}  // namespace timer
