// Process and system applets for the `/bin/toolbox` multi-call program: ps,
// kill, and poweroff. These are the former `/bin/ps` utility and shell
// builtins, adapted to the applet exit-status and diagnostic conventions.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "applet.h"
#include "crt/err.h"
#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"
#include "util/ascii.h"

namespace {

constexpr std::size_t MAX_ENTRIES = 64;

[[nodiscard]] std::string_view bounded_name(const char (&buf)[uapi::PROC_NAME_MAX]) noexcept {
    std::size_t len = 0;
    while(len < uapi::PROC_NAME_MAX && buf[len] != '\0') {
        ++len;
    }
    return len == 0 ? std::string_view{"-"} : std::string_view{buf, len};
}

}  // namespace

namespace toolbox {

int applet_ps(applet_args args) noexcept {
    (void)args;
    uapi::proc_info entries[MAX_ENTRIES]{};
    const int64_t count = user::sys::proc_list(entries, MAX_ENTRIES);
    if(count < 0) {
        user::eprintln("ps: proc_list failed (err={})", count);
        return 1;
    }

    user::println("{:<5} {:<8} {:<8} {}", "PID", "STATE", "THREADS", "NAME");
    for(int64_t i = 0; i < count; ++i) {
        const uapi::proc_info& info = entries[i];
        user::println("{:<5} {:<8} {:<8} {}",
                      info.pid,
                      static_cast<uapi::ProcState>(info.state),
                      info.thread_count,
                      bounded_name(info.name));
    }
    return 0;
}

int applet_kill(applet_args args) noexcept {
    if(args.size() != 2) {
        user::eprintln("usage: kill <pid>");
        return 1;
    }
    const std::optional<uint64_t> pid = ascii::parse_int<uint64_t>(args[1]);
    if(!pid.has_value()) {
        user::eprintln("usage: kill <pid>");
        return 1;
    }

    auto proc_fd = user::sys::open_process(*pid);
    if(!proc_fd.has_value()) {
        if(proc_fd.error() == uapi::err::PERM) {
            user::eprintln("kill: pid {} cannot be terminated", *pid);
        } else if(proc_fd.error() == uapi::err::SRCH) {
            user::eprintln("kill: pid {} not found", *pid);
        } else {
            user::eprintln("kill: open_process({}) failed (err={})", *pid, proc_fd.error());
        }
        return 1;
    }

    const int64_t err = user::sys::kill(proc_fd->get(), -9);
    if(err < 0) {
        user::eprintln("kill: pid {} failed (err={})", *pid, err);
        return 1;
    }
    return 0;
}

int applet_poweroff(applet_args args) noexcept {
    if(args.size() > 1) {
        user::eprintln("usage: poweroff");
        return 1;
    }
    user::println("shutting down...");
    const int64_t err = user::sys::shutdown(0);
    if(err < 0) {
        user::eprintln("poweroff: no power device attached");
        return 1;
    }
    return 0;
}

}  // namespace toolbox
