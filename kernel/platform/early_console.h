#pragma once

// Early boot console: zero-dependency, polled-only output sink attached before
// memory management, paging, locks, interrupts, or the driver core exist.
//
// Backed by OpenSBI Debug Console (DBCN) so `platform/` requires no hardware
// UART register definitions or FDT lookup to emit early diagnostics and panics
// until a formal `console::Sink` driver takes over via `console::attach()`.

namespace platform {

// Best-effort attach an output-only early console sink via OpenSBI DBCN.
//
// Silent contract: never logs, never asserts, never allocates, and takes no
// locks. Returning false is nonfatal -- early output is simply dropped until a
// formal console driver probes.
[[nodiscard]] bool attach_early_console() noexcept;

}  // namespace platform
