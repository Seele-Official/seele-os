// User-mode `ps` utility: prints a snapshot of all live kernel/user processes.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"

namespace {

constexpr size_t MAX_ENTRIES = 64;

[[nodiscard]] std::string_view state_name(uint32_t state) noexcept {
    switch(static_cast<uapi::ProcState>(state)) {
        case uapi::ProcState::Alive: return "alive";
        case uapi::ProcState::Exiting: return "exiting";
        case uapi::ProcState::Exited: return "exited";
    }
    return "unknown";
}

[[nodiscard]] std::string_view bounded_name(const char (&buf)[uapi::PROC_NAME_MAX]) noexcept {
    size_t len = 0;
    while(len < uapi::PROC_NAME_MAX && buf[len] != '\0') {
        ++len;
    }
    return len == 0 ? std::string_view{"-"} : std::string_view{buf, len};
}

}  // namespace

int main() {
    uapi::proc_info entries[MAX_ENTRIES]{};
    const int64_t count = user::sys::proc_list(entries, MAX_ENTRIES);
    if(count < 0) {
        user::println("ps: proc_list failed (err={})", count);
        return 1;
    }

    user::println("{:<5} {:<8} {:<8} {}", "PID", "STATE", "THREADS", "NAME");
    for(int64_t i = 0; i < count; ++i) {
        const uapi::proc_info& info = entries[i];
        user::println("{:<5} {:<8} {:<8} {}",
                      info.pid,
                      state_name(info.state),
                      info.thread_count,
                      bounded_name(info.name));
    }
    return 0;
}
