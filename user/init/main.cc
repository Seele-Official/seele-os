// PID 1 init for seele-os.
//
// The kernel starts `/sbin/init` with console stdio already installed. Init is
// a minimal supervisor: it spawns `/bin/sh`, waits for it to finish, reports
// the termination status, and respawns it. Failing to spawn the shell is fatal
// because no other process can restore the interactive session.

#include <cstdint>
#include <string_view>

#include "crt/err.h"
#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"

namespace {

constexpr std::string_view SHELL_PATH = "/bin/sh";

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;

    uapi::str_slice argv_slices[] = {
        uapi::str_slice{
                        .ptr = SHELL_PATH.data(),
                        .len = SHELL_PATH.size(),
                        },
    };

    while(true) {
        uint64_t child_pid = 0;
        const uapi::spawn_opts opts{
            .argv = argv_slices,
            .argc = 1,
            .fd_map = nullptr,
            .fd_map_count = 0,
            .pid_out = &child_pid,
        };

        auto proc_fd = user::sys::spawn(SHELL_PATH, &opts);
        if(!proc_fd.has_value()) {
            user::eprintln("init: failed to spawn {}: {} (err={})",
                           SHELL_PATH,
                           user::err_text(proc_fd.error()),
                           proc_fd.error());
            return 1;
        }

        uapi::wait_status status{};
        const int64_t wait_err = user::sys::wait(proc_fd->get(), &status);
        proc_fd->reset();

        if(wait_err < 0) {
            user::eprintln("init: wait for {} failed: {} (err={})",
                           SHELL_PATH,
                           user::err_text(wait_err),
                           wait_err);
        } else if(status.fault_cause != 0) {
            user::eprintln("init: {} (pid {}) faulted (cause={:#x}); restarting",
                           SHELL_PATH,
                           child_pid,
                           status.fault_cause);
        } else {
            user::eprintln("init: {} (pid {}) exited with {}; restarting",
                           SHELL_PATH,
                           child_pid,
                           status.code);
        }
    }

    return 0;
}
