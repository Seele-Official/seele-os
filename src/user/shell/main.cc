// Interactive user-mode shell for seele-os.
//
// Runs in U-mode as a standalone ELF64 executable embedded into the kernel and
// communicates exclusively through seele-os syscalls.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"

namespace {

constexpr std::size_t LINE_CAPACITY = 128;

struct input_line {
    char text[LINE_CAPACITY]{};
    std::size_t length = 0;
};

struct command_line {
    std::string_view command;
    std::string_view arguments;
};

void write_char(char c) noexcept {
    user::write_all(uapi::STDOUT_FD, std::string_view{&c, 1});
}

void prompt() noexcept {
    user::print("seele> ");
}

// Trim trailing ASCII spaces without calling string_view::substr().
[[nodiscard]] std::string_view trim_right(std::string_view text) noexcept {
    std::size_t len = text.size();
    while(len > 0 && text[len - 1] == ' ') {
        --len;
    }
    return std::string_view{text.data(), len};
}

// Split "[spaces]command [spaces]arguments", keeping the argument text intact.
// Slices are built by hand rather than with string_view::substr() to avoid
// pulling std::terminate() into freestanding builds.
[[nodiscard]] command_line parse(std::string_view input) noexcept {
    std::size_t begin = 0;
    while(begin < input.size() && input[begin] == ' ') {
        ++begin;
    }

    std::size_t end = begin;
    while(end < input.size() && input[end] != ' ') {
        ++end;
    }

    std::size_t arguments = end;
    while(arguments < input.size() && input[arguments] == ' ') {
        ++arguments;
    }

    return command_line{
        std::string_view{input.data() + begin,     end - begin             },
        std::string_view{input.data() + arguments, input.size() - arguments},
    };
}

[[nodiscard]] std::optional<uint64_t> parse_uint64(std::string_view text) noexcept {
    text = trim_right(text);
    if(text.empty()) {
        return std::nullopt;
    }
    uint64_t value = 0;
    for(char c: text) {
        if(c < '0' || c > '9') {
            return std::nullopt;
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if(value > (UINT64_MAX - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    return value;
}

// Read and echo one input line; Ctrl-C cancels the current line without exiting.
[[nodiscard]] bool read_line(input_line& line) noexcept {
    line.length = 0;

    while(true) {
        char c = '\0';
        const int64_t n = user::sys::read(uapi::STDIN_FD, &c, 1);
        if(n <= 0) {
            continue;
        }

        switch(c) {
            case '\r':
            case '\n': {
                write_char('\n');
                return true;
            }
            case 0x7f:  // DEL from a typical terminal
            case '\b': {
                if(line.length != 0) {
                    --line.length;
                    user::write_all(uapi::STDOUT_FD, "\b \b");
                }
                break;
            }
            case 0x03: {  // Ctrl-C: abandon the line, keep the shell alive
                user::write_all(uapi::STDOUT_FD, "^C\n");
                line.length = 0;
                return false;
            }
            default: {
                if(c >= ' ' && c <= '~' && line.length + 1 < LINE_CAPACITY) {
                    line.text[line.length++] = c;
                    write_char(c);
                }
                break;
            }
        }
    }
}

void print_help() noexcept {
    user::println("builtins:");
    user::println("  help          show this list");
    user::println("  echo <text>   print <text>");
    user::println("  kill <pid>    terminate user process <pid>");
    user::println("  poweroff      shut down the system");
    user::println("");
    user::println("programs (append ' &' to run in background):");
    user::println("  ps            list live processes");
    user::println("  mtdemo        multi-threaded user demo");
    user::println("  spin          background loop (try 'spin &' then 'kill <pid>')");
}

void run_kill(std::string_view args) noexcept {
    const std::optional<uint64_t> pid = parse_uint64(args);
    if(!pid.has_value()) {
        user::println("usage: kill <pid>");
        return;
    }

    const int64_t handle = user::sys::open_process(*pid);
    if(handle < 0) {
        if(handle == uapi::err::PERM) {
            user::println("shell: kill: pid {} cannot be terminated", *pid);
        } else if(handle == uapi::err::SRCH) {
            user::println("shell: kill: pid {} not found", *pid);
        } else {
            user::println("shell: kill: open_process({}) failed (err={})", *pid, handle);
        }
        return;
    }

    const int64_t err = user::sys::kill(static_cast<uint64_t>(handle), -9);
    (void)user::sys::close(static_cast<uint64_t>(handle));
    if(err < 0) {
        user::println("shell: kill: pid {} failed (err={})", *pid, err);
    }
}

void run_program(std::string_view name, std::string_view args) noexcept {
    const std::string_view trimmed = trim_right(args);
    bool background = false;
    if(trimmed == "&") {
        background = true;
    } else if(!trimmed.empty()) {
        user::println("shell: {}: arguments are not supported (use '&' for background)", name);
        return;
    }

    uint64_t child_pid = 0;
    const int64_t handle = user::sys::spawn(name, &child_pid);
    if(handle < 0) {
        if(handle == uapi::err::NOENT) {
            user::println("shell: {}: command not found (type 'help')", name);
        } else {
            user::println("shell: {}: spawn failed (err={})", name, handle);
        }
        return;
    }

    const auto h = static_cast<uint64_t>(handle);
    if(background) {
        (void)user::sys::close(h);
        user::println("[bg] pid {}", child_pid);
        return;
    }

    uapi::wait_status status{};
    const int64_t wait_err = user::sys::wait(h, &status);
    (void)user::sys::close(h);
    if(wait_err < 0) {
        user::println("shell: {}: wait failed (err={})", name, wait_err);
        return;
    }
    if(status.fault_cause != 0) {
        user::println("shell: {} (pid {}) faulted (cause={:#x})",
                      name,
                      child_pid,
                      status.fault_cause);
    } else if(status.code != 0) {
        user::println("shell: {} (pid {}) exited with {}", name, child_pid, status.code);
    }
}

void execute(const input_line& line) noexcept {
    const command_line command = parse(std::string_view{line.text, line.length});
    if(command.command.empty()) {
        return;
    }

    if(command.command == "help") {
        print_help();
    } else if(command.command == "echo") {
        user::println("{}", command.arguments);
    } else if(command.command == "kill") {
        run_kill(command.arguments);
    } else if(command.command == "poweroff") {
        user::println("shutting down...");
        const int64_t err = user::sys::shutdown(0);
        if(err < 0) {
            user::println("shell: poweroff: no power device attached");
        }
    } else {
        run_program(command.command, command.arguments);
    }
}

}  // namespace

int main() {
    user::println("seele-os shell: type 'help' for commands");

    input_line line;
    while(true) {
        prompt();
        if(!read_line(line)) {
            continue;
        }
        execute(line);
    }
}
