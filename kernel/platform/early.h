#pragma once

// Early boot SBI fallbacks: zero-dependency, polled-only console output and
// power control attached before DTB parsing, memory management, paging, locks,
// interrupts, or the driver core exist.
//
// Backed by OpenSBI Debug Console (DBCN) and System Reset (SRST) so early boot
// diagnostics and invalid-DTB panics can still report and shut down cleanly
// until formal platform drivers take over via `console::attach()` and
// `dev::attach()`.

namespace platform::early {

struct status {
    bool console = false;
    bool power = false;
};

// Best-effort attach the early output-only console sink (SBI DBCN) and
// fallback power device (SBI SRST).
//
// Silent contract: never logs, never asserts, never allocates, and takes no
// locks. Missing extensions are nonfatal -- early output is dropped and power
// control remains unavailable until formal drivers probe.
[[nodiscard]] status init() noexcept;

}  // namespace platform::early
