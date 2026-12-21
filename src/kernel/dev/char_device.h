#pragma once

// Schedulable bidirectional character-device interface and active console
// character-device binding for interactive I/O (syscalls).
//
// `dev::CharDevice` is strictly orthogonal to `console::Sink`
// (diag/console_sink.h):
//   - `console::Sink` serves non-scheduling kernel log and lock-free panic
//     paths.
//   - `dev::CharDevice` serves schedulable thread-context byte streams (`read`
//     / `write` may sleep on wait queues until hardware interrupts make
//     progress).
//
// Backends live in static storage or the driver arena and are never freed; the
// binding below borrows the probed object pointer for the rest of the kernel.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>

namespace dev {

class CharDevice {
public:
    // Schedulable thread-context read. Blocks interruptibly until at least one
    // input byte is available, then copies 1..buffer.size() currently available
    // bytes and returns the byte count (0 if `buffer` is empty or panic is
    // latched), or negative `uapi::err::*` (`uapi::err::INTR` if interrupted
    // before reading any bytes).
    //
    // Preconditions: current thread is non-idle, interrupts enabled (SIE = 1),
    // and no spinlock held.
    [[nodiscard]] virtual std::expected<std::size_t, int64_t>
        read(std::span<char> buffer) noexcept = 0;

    // Schedulable thread-context write. Enqueues all bytes in `data` for
    // transmission, sleeping interruptibly on backpressure until buffer space
    // becomes available. Returns the number of bytes accepted (`data.size()`, or
    // fewer if panic is latched or interrupted mid-write), or negative
    // `uapi::err::*` (`uapi::err::INTR` if interrupted before accepting any
    // bytes).
    //
    // Preconditions: current thread is non-idle, interrupts enabled (SIE = 1),
    // and no spinlock held.
    [[nodiscard]] virtual std::expected<std::size_t, int64_t>
        write(std::span<const char> data) noexcept = 0;

protected:
    // Devices live in static storage or the driver arena and are never freed.
    ~CharDevice() = default;
};

// Bind `device` as the active interactive console character device used by
// user-space stdio syscalls until a VFS / per-process file descriptor table
// exists. Called by the driver core when a probed object exposes
// `dev::CharDevice`.
void attach(CharDevice& device) noexcept;

// Borrow the active interactive character device, or nullptr if none is bound.
[[nodiscard]] CharDevice* active_char() noexcept;

}  // namespace dev
