// Minimal freestanding C/C++ runtime for seele-os user executables.

#include <cstddef>
#include <cstdint>
#include <source_location>
#include <string_view>

#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"
#include "util/assert.h"
#include "util/format.h"

extern "C" {

    using init_fn = void (*)();
    extern init_fn __init_array_start[];
    extern init_fn __init_array_end[];

    int main(int argc, char** argv);

    [[noreturn]] void __user_start(int argc, char** argv) noexcept {
        for(init_fn* fn = __init_array_start; fn != __init_array_end; ++fn) {
            (*fn)();
        }

        const int status = main(argc, argv);
        user::sys::exit(static_cast<int64_t>(status));
    }

    [[noreturn]] void __user_thread_start(uint64_t frame_addr) noexcept {
        const auto frame =
            *reinterpret_cast<const user::sys::detail::thread_start_frame*>(frame_addr);
        frame.entry(frame.arg);
        user::sys::thread_exit();
    }

    [[noreturn]] void abort() noexcept {
        static constexpr char MSG[] = "user: abort() called\n";
        (void)user::sys::write(uapi::STDERR_FD, MSG, sizeof(MSG) - 1);
        user::sys::exit(134);
    }

    [[noreturn]] void __cxa_pure_virtual() noexcept {
        static constexpr char MSG[] = "user: pure virtual function called\n";
        (void)user::sys::write(uapi::STDERR_FD, MSG, sizeof(MSG) - 1);
        user::sys::exit(134);
    }

    [[noreturn]] void __cxa_deleted_virtual() noexcept {
        static constexpr char MSG[] = "user: deleted virtual function called\n";
        (void)user::sys::write(uapi::STDERR_FD, MSG, sizeof(MSG) - 1);
        user::sys::exit(134);
    }

}  // extern "C"

void debug::vassert_fail(std::source_location location,
                         const char* condition,
                         std::string_view fmt,
                         format_args args) noexcept {
    user::FdSink sink{uapi::STDERR_FD};
    ::format_to(sink,
                "user: assertion failed at {}:{}: {}",
                location.file_name(),
                location.line(),
                condition != nullptr ? condition : "(null)");
    if(!fmt.empty()) {
        sink.write(": ");
        ::vformat_to(sink, fmt, args);
    }
    sink.putc('\n');
    // user::sys::exit() is [[noreturn]] and does not unwind local destructors.
    sink.flush();
    user::sys::exit(134);
}
