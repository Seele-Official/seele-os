// Kernel C++ abort hook.
//
// No kernel source calls abort() directly. It exists because libstdc++'s
// failure paths reference it even with -fno-exceptions: std::get() on the
// wrong variant alternative, value() on an empty optional/expected, and -- in
// Debug builds -- every __glibcxx_assert() in the headers (the freestanding
// headers use the non-verbose assertion path, which lowers to abort()).
//
// abort() lives in `kernel/cxx/abort.cc` (rather than `libs/libc`) so the
// shared freestanding C string library stays decoupled from the kernel's
// panic() implementation. Wiring abort() directly to panic() ensures a
// libstdc++ precondition failure prints a message and stack trace instead of
// parking the hart silently.

extern "C" {
    [[noreturn]] void panic(const char* message);

    [[noreturn]] void abort(void) {
        panic("abort() called");
    }
}
