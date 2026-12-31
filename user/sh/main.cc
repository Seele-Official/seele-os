// Interactive user-mode shell for seele-os.
//
// Runs in U-mode as a standalone ELF64 executable loaded from /bin/sh and
// communicates exclusively through seele-os syscalls. The shell owns command
// parsing, job control, and the interactive line editor; only builtins that
// mutate shell state stay in-process (`cd`, `exit`). A command name containing
// '/' is spawned directly, while a bare name `name` is mapped to
// `/bin/toolbox` with argv `{"/bin/toolbox", name, args...}` so applets live in
// the toolbox multi-call binary instead of this shell. A bare `toolbox`
// forwards its operands without inserting `toolbox` as an applet name, so
// `toolbox <applet>` and the no-argument help path work from the shell.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

#include "crt/err.h"
#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"
#include "util/ascii.h"

namespace {

constexpr std::size_t LINE_CAPACITY = 256;
constexpr std::size_t MAX_TOKENS = uapi::MAX_ARGC + 4;

constexpr std::string_view TOOLBOX_PATH = "/bin/toolbox";

struct input_line {
    char text[LINE_CAPACITY]{};
    std::size_t length = 0;
};

struct parsed_command {
    std::string_view args[uapi::MAX_ARGC]{};
    std::size_t argc = 0;
    std::optional<std::string_view> redirect_out{};
    bool background = false;
};

void write_char(char c) noexcept {
    user::write_all(uapi::STDOUT_FD, std::string_view{&c, 1});
}

void prompt() noexcept {
    user::print("seele> ");
}

[[nodiscard]] uapi::str_slice make_slice(std::string_view text) noexcept {
    return uapi::str_slice{
        .ptr = text.data(),
        .len = text.size(),
    };
}

// Tokenize `input` by ASCII space/tab, extract optional `> <file>` output
// redirection and trailing `&` background execution, and populate `out`.
// Slices are built by hand rather than with `string_view::substr()` to avoid
// pulling `std::terminate()` into freestanding builds.
[[nodiscard]] bool parse(std::string_view input, parsed_command& out) noexcept {
    out = parsed_command{};

    std::string_view tokens[MAX_TOKENS]{};
    std::size_t token_count = 0;

    std::size_t pos = 0;
    while(pos < input.size()) {
        while(pos < input.size() && ascii::is_blank(input[pos])) {
            ++pos;
        }
        if(pos >= input.size()) {
            break;
        }
        const std::size_t start = pos;
        while(pos < input.size() && !ascii::is_blank(input[pos])) {
            ++pos;
        }
        if(token_count >= MAX_TOKENS) {
            user::eprintln("sh: too many arguments");
            return false;
        }
        tokens[token_count++] = std::string_view{input.data() + start, pos - start};
    }

    if(token_count == 0) {
        return true;
    }

    if(tokens[token_count - 1] == "&") {
        out.background = true;
        --token_count;
        if(token_count == 0) {
            user::eprintln("sh: syntax error near '&'");
            return false;
        }
    }

    for(std::size_t i = 0; i < token_count; ++i) {
        const std::string_view tok = tokens[i];
        if(tok == ">") {
            if(out.redirect_out.has_value()) {
                user::eprintln("sh: multiple output redirections not supported");
                return false;
            }
            if(i + 1 >= token_count) {
                user::eprintln("sh: syntax error: expected filename after '>'");
                return false;
            }
            const std::string_view next = tokens[++i];
            if(next == ">" || next == "&") {
                user::eprintln("sh: syntax error near '{}'", next);
                return false;
            }
            out.redirect_out = next;
        } else if(tok[0] == '>') {
            if(out.redirect_out.has_value()) {
                user::eprintln("sh: multiple output redirections not supported");
                return false;
            }
            out.redirect_out = std::string_view{tok.data() + 1, tok.size() - 1};
        } else {
            if(out.argc >= uapi::MAX_ARGC) {
                user::eprintln("sh: too many arguments (max {})", uapi::MAX_ARGC);
                return false;
            }
            out.args[out.argc++] = tok;
        }
    }

    if(out.argc == 0) {
        user::eprintln("sh: missing command");
        return false;
    }

    return true;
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
                if(ascii::is_print(c) && line.length + 1 < LINE_CAPACITY) {
                    line.text[line.length++] = c;
                    write_char(c);
                }
                break;
            }
        }
    }
}

// `cd` stays builtin because changing the working directory only affects the
// shell's own process state; children spawned later inherit it from us.
void run_cd(const parsed_command& cmd) noexcept {
    if(cmd.argc > 2) {
        user::eprintln("usage: cd [path]");
        return;
    }
    const std::string_view target = cmd.argc == 2 ? cmd.args[1] : std::string_view{"/"};
    const int64_t err = user::sys::chdir(target);
    if(err < 0) {
        user::eprintln("cd: {}: {} (err={})", target, user::err_text(err), err);
    }
}

// `exit` stays builtin because it terminates the shell process itself.
void run_exit(const parsed_command& cmd) noexcept {
    if(cmd.argc > 2) {
        user::eprintln("usage: exit [status]");
        return;
    }

    int64_t status = 0;
    if(cmd.argc == 2) {
        const std::optional<int64_t> parsed = ascii::parse_int<int64_t>(cmd.args[1]);
        if(!parsed.has_value()) {
            user::eprintln("usage: exit [status]");
            return;
        }
        status = *parsed;
    }

    user::sys::exit(status);
}

[[nodiscard]] bool is_builtin(std::string_view name) noexcept {
    return name == "cd" || name == "exit";
}

void dispatch_builtin(const parsed_command& cmd) noexcept {
    const std::string_view name = cmd.args[0];
    if(name == "cd") {
        run_cd(cmd);
    } else if(name == "exit") {
        run_exit(cmd);
    }
}

void run_builtin(const parsed_command& cmd) noexcept {
    if(cmd.background) {
        user::eprintln("sh: {}: background '&' is only supported for external programs",
                       cmd.args[0]);
        return;
    }

    if(!cmd.redirect_out.has_value()) {
        dispatch_builtin(cmd);
        return;
    }

    auto out_fd = user::sys::open(*cmd.redirect_out,
                                  uapi::O_WRONLY | uapi::O_CREAT | uapi::O_TRUNC,
                                  uapi::MODE_DEFAULT_FILE);
    if(!out_fd.has_value()) {
        user::eprintln("sh: {}: {} (err={})",
                       *cmd.redirect_out,
                       user::err_text(out_fd.error()),
                       out_fd.error());
        return;
    }

    auto saved_stdout = user::sys::dup(uapi::STDOUT_FD);
    if(!saved_stdout.has_value()) {
        user::eprintln("sh: dup(stdout) failed (err={})", saved_stdout.error());
        return;
    }

    if(const int64_t err = user::sys::dup2(out_fd->get(), uapi::STDOUT_FD); err < 0) {
        user::eprintln("sh: dup2 failed (err={})", err);
        return;
    }
    out_fd->reset();

    dispatch_builtin(cmd);

    (void)user::sys::dup2(saved_stdout->get(), uapi::STDOUT_FD);
}

void run_program(const parsed_command& cmd) noexcept {
    const std::string_view name = cmd.args[0];
    const bool bare = name.find('/') == std::string_view::npos;
    const bool direct_toolbox = bare && name == "toolbox";
    const bool mapped_applet = bare && !direct_toolbox;

    // Bare applet names are routed through `/bin/toolbox`, whose argv carries
    // the applet name after argv[0]; that extra slot counts against MAX_ARGC.
    if(mapped_applet && cmd.argc + 1 > uapi::MAX_ARGC) {
        user::eprintln("sh: too many arguments (max {} arguments for toolbox commands)",
                       uapi::MAX_ARGC - 1);
        return;
    }

    uapi::str_slice argv_slices[uapi::MAX_ARGC]{};
    std::size_t argv_count = 0;
    std::string_view spawn_path = name;
    if(bare) {
        spawn_path = TOOLBOX_PATH;
        argv_slices[argv_count++] = make_slice(TOOLBOX_PATH);
        const std::size_t first_arg = direct_toolbox ? 1 : 0;
        for(std::size_t i = first_arg; i < cmd.argc; ++i) {
            argv_slices[argv_count++] = make_slice(cmd.args[i]);
        }
    } else {
        for(std::size_t i = 0; i < cmd.argc; ++i) {
            argv_slices[argv_count++] = make_slice(cmd.args[i]);
        }
    }

    user::sys::UniqueFd out_fd{};
    uapi::spawn_fd_map fd_map{};
    if(cmd.redirect_out.has_value()) {
        auto opened = user::sys::open(*cmd.redirect_out,
                                      uapi::O_WRONLY | uapi::O_CREAT | uapi::O_TRUNC,
                                      uapi::MODE_DEFAULT_FILE);
        if(!opened.has_value()) {
            user::eprintln("sh: {}: {} (err={})",
                           *cmd.redirect_out,
                           user::err_text(opened.error()),
                           opened.error());
            return;
        }
        out_fd = std::move(*opened);
        fd_map = uapi::spawn_fd_map{
            .child_fd = uapi::STDOUT_FD,
            .parent_fd = out_fd.get(),
        };
    }

    uint64_t child_pid = 0;
    const uapi::spawn_opts opts{
        .argv = argv_slices,
        .argc = argv_count,
        .fd_map = out_fd ? &fd_map : nullptr,
        .fd_map_count = out_fd ? 1U : 0U,
        .pid_out = &child_pid,
    };

    auto proc_fd = user::sys::spawn(spawn_path, &opts);
    out_fd.reset();

    if(!proc_fd.has_value()) {
        if(proc_fd.error() == uapi::err::NOENT) {
            if(bare) {
                // Bare names only fail here when the toolbox binary itself is missing.
                user::eprintln("sh: {}: command not found", spawn_path);
            } else {
                user::eprintln("sh: {}: command not found (type 'help')", spawn_path);
            }
        } else {
            user::eprintln("sh: {}: spawn failed: {} (err={})",
                           spawn_path,
                           user::err_text(proc_fd.error()),
                           proc_fd.error());
        }
        return;
    }

    if(cmd.background) {
        proc_fd->reset();
        user::println("[bg] pid {}", child_pid);
        return;
    }

    uapi::wait_status status{};
    const int64_t wait_err = user::sys::wait(proc_fd->get(), &status);
    proc_fd->reset();
    if(wait_err < 0) {
        user::eprintln("sh: {}: wait failed (err={})", name, user::err_text(wait_err));
        return;
    }
    if(status.fault_cause != 0) {
        user::eprintln("sh: {} (pid {}) faulted (cause={:#x})",
                       name,
                       child_pid,
                       status.fault_cause);
    } else if(status.code != 0) {
        user::eprintln("sh: {} (pid {}) exited with {}", name, child_pid, status.code);
    }
}

void execute(const input_line& line) noexcept {
    parsed_command cmd{};
    if(!parse(std::string_view{line.text, line.length}, cmd)) {
        return;
    }
    if(cmd.argc == 0) {
        return;
    }

    if(is_builtin(cmd.args[0])) {
        run_builtin(cmd);
    } else {
        run_program(cmd);
    }
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    user::println("seele-os sh: type 'help' for toolbox applets (builtins: cd, exit)");

    input_line line;
    while(true) {
        prompt();
        if(!read_line(line)) {
            continue;
        }
        execute(line);
    }
}
