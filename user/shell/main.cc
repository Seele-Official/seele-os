// Interactive user-mode shell for seele-os.
//
// Runs in U-mode as a standalone ELF64 executable loaded from /bin/shell and
// communicates exclusively through seele-os syscalls.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"
#include "util/ascii.h"
#include "util/path.h"

namespace {

constexpr std::size_t LINE_CAPACITY = 256;
constexpr std::size_t MAX_TOKENS = uapi::MAX_ARGC + 4;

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

template <std::size_t N>
[[nodiscard]] std::string_view bounded_cstr(const char (&buf)[N]) noexcept {
    std::size_t len = 0;
    while(len < N && buf[len] != '\0') {
        ++len;
    }
    return std::string_view{buf, len};
}

[[nodiscard]] std::string_view err_text(int64_t err) noexcept {
    switch(err) {
        case uapi::err::PERM: return "permission denied";
        case uapi::err::NOENT: return "no such file or directory";
        case uapi::err::SRCH: return "no such process";
        case uapi::err::INTR: return "interrupted";
        case uapi::err::IO: return "I/O error";
        case uapi::err::TOOBIG: return "argument list too long";
        case uapi::err::NOEXEC: return "exec format error";
        case uapi::err::BADF: return "bad file descriptor";
        case uapi::err::NOMEM: return "out of memory";
        case uapi::err::ACCES: return "access denied";
        case uapi::err::FAULT: return "bad address";
        case uapi::err::BUSY: return "resource busy";
        case uapi::err::EXIST: return "already exists";
        case uapi::err::XDEV: return "cross-directory rename not supported";
        case uapi::err::NODEV: return "no such device";
        case uapi::err::NOTDIR: return "not a directory";
        case uapi::err::ISDIR: return "is a directory";
        case uapi::err::INVAL: return "invalid argument";
        case uapi::err::MFILE: return "too many open files";
        case uapi::err::NOSPC: return "no space left";
        case uapi::err::SPIPE: return "illegal seek on stream";
        case uapi::err::ROFS: return "read-only filesystem";
        case uapi::err::RANGE: return "buffer too small";
        case uapi::err::NAMETOOLONG: return "path too long";
        case uapi::err::NOTEMPTY: return "directory not empty";
        case uapi::err::NOTSUP: return "not supported";
        default: return "unknown error";
    }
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
            user::eprintln("shell: too many arguments");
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
            user::eprintln("shell: syntax error near '&'");
            return false;
        }
    }

    for(std::size_t i = 0; i < token_count; ++i) {
        const std::string_view tok = tokens[i];
        if(tok == ">") {
            if(out.redirect_out.has_value()) {
                user::eprintln("shell: multiple output redirections not supported");
                return false;
            }
            if(i + 1 >= token_count) {
                user::eprintln("shell: syntax error: expected filename after '>'");
                return false;
            }
            const std::string_view next = tokens[++i];
            if(next == ">" || next == "&") {
                user::eprintln("shell: syntax error near '{}'", next);
                return false;
            }
            out.redirect_out = next;
        } else if(tok[0] == '>') {
            if(out.redirect_out.has_value()) {
                user::eprintln("shell: multiple output redirections not supported");
                return false;
            }
            out.redirect_out = std::string_view{tok.data() + 1, tok.size() - 1};
        } else {
            if(out.argc >= uapi::MAX_ARGC) {
                user::eprintln("shell: too many arguments (max {})", uapi::MAX_ARGC);
                return false;
            }
            out.args[out.argc++] = tok;
        }
    }

    if(out.argc == 0) {
        user::eprintln("shell: missing command");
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

void print_help() noexcept {
    user::println("builtins (support '> <file>' output redirection):");
    user::println("  help              show this list");
    user::println("  echo [args...]    print arguments");
    user::println("  pwd               print working directory");
    user::println("  cd [path]         change working directory (default '/')");
    user::println("  ls [path]         list directory or file (default '.')");
    user::println("  cat <file...>     print file contents");
    user::println("  mkdir <dir...>    create directory");
    user::println("  rm <path...>      remove file or empty directory");
    user::println("  mv <old> <new>    rename within same directory");
    user::println("  stat <path...>    show file or directory metadata");
    user::println("  touch <file...>   create empty file if missing");
    user::println("  kill <pid>        terminate user process <pid>");
    user::println("  poweroff          shut down the system");
    user::println("");
    user::println("programs in /bin or explicit path (support args, '> <file>', trailing '&'):");
    user::println("  ps                list live processes");
    user::println("  mtdemo            multi-threaded user demo");
    user::println("  spin [args...]    background loop (try 'spin &' then 'kill <pid>')");
}

void run_echo(const parsed_command& cmd) noexcept {
    user::FdSink out{uapi::STDOUT_FD};
    for(std::size_t i = 1; i < cmd.argc; ++i) {
        if(i > 1) {
            out.putc(' ');
        }
        out.write(cmd.args[i]);
    }
    out.putc('\n');
}

void run_pwd(const parsed_command& cmd) noexcept {
    if(cmd.argc > 1) {
        user::eprintln("usage: pwd");
        return;
    }
    char buf[uapi::PATH_MAX + 1]{};
    const int64_t len = user::sys::getcwd(buf, sizeof(buf));
    if(len <= 0) {
        user::eprintln("pwd: {} (err={})", err_text(len), len);
        return;
    }
    user::println("{}", std::string_view{buf, static_cast<std::size_t>(len - 1)});
}

void run_cd(const parsed_command& cmd) noexcept {
    if(cmd.argc > 2) {
        user::eprintln("usage: cd [path]");
        return;
    }
    const std::string_view target = cmd.argc == 2 ? cmd.args[1] : std::string_view{"/"};
    const int64_t err = user::sys::chdir(target);
    if(err < 0) {
        user::eprintln("cd: {}: {} (err={})", target, err_text(err), err);
    }
}

void print_ls_entry(std::string_view name, const uapi::stat_info& st) noexcept {
    std::string_view kind = "file";
    if((st.mode & uapi::MODE_DIR) != 0) {
        kind = "dir";
    } else if((st.id.type & uapi::QID_STREAM) != 0) {
        kind = "strm";
    }
    user::println("{:<4} {:>8} {}", kind, st.length, name);
}

void run_ls(const parsed_command& cmd) noexcept {
    if(cmd.argc > 2) {
        user::eprintln("usage: ls [path]");
        return;
    }
    const std::string_view target = cmd.argc == 2 ? cmd.args[1] : std::string_view{"."};

    uapi::stat_info st{};
    if(const int64_t err = user::sys::stat(target, &st); err < 0) {
        user::eprintln("ls: {}: {} (err={})", target, err_text(err), err);
        return;
    }

    if((st.mode & uapi::MODE_DIR) == 0) {
        print_ls_entry(target, st);
        return;
    }

    auto fd = user::sys::open(target, uapi::O_RDONLY);
    if(!fd.has_value()) {
        user::eprintln("ls: {}: {} (err={})", target, err_text(fd.error()), fd.error());
        return;
    }

    constexpr std::size_t BATCH = 16;
    uapi::dir_entry entries[BATCH]{};
    while(true) {
        const int64_t count = user::sys::readdir(fd->get(), entries, BATCH);
        if(count < 0) {
            user::eprintln("ls: {}: {} (err={})", target, err_text(count), count);
            return;
        }
        if(count == 0) {
            break;
        }
        for(int64_t i = 0; i < count; ++i) {
            print_ls_entry(bounded_cstr(entries[i].name), entries[i]);
        }
    }
}

void run_cat(const parsed_command& cmd) noexcept {
    if(cmd.argc < 2) {
        user::eprintln("usage: cat <file...>");
        return;
    }

    char buf[256]{};
    for(std::size_t i = 1; i < cmd.argc; ++i) {
        const std::string_view path = cmd.args[i];
        auto fd = user::sys::open(path, uapi::O_RDONLY);
        if(!fd.has_value()) {
            user::eprintln("cat: {}: {} (err={})", path, err_text(fd.error()), fd.error());
            continue;
        }
        while(true) {
            const int64_t n = user::sys::read(fd->get(), buf, sizeof(buf));
            if(n < 0) {
                user::eprintln("cat: {}: {} (err={})", path, err_text(n), n);
                break;
            }
            if(n == 0) {
                break;
            }
            user::write_all(uapi::STDOUT_FD, std::string_view{buf, static_cast<std::size_t>(n)});
        }
    }
}

void run_mkdir(const parsed_command& cmd) noexcept {
    if(cmd.argc < 2) {
        user::eprintln("usage: mkdir <dir...>");
        return;
    }
    for(std::size_t i = 1; i < cmd.argc; ++i) {
        const int64_t err = user::sys::mkdir(cmd.args[i], uapi::MODE_DEFAULT_DIR);
        if(err < 0) {
            user::eprintln("mkdir: {}: {} (err={})", cmd.args[i], err_text(err), err);
        }
    }
}

void run_rm(const parsed_command& cmd) noexcept {
    if(cmd.argc < 2) {
        user::eprintln("usage: rm <path...>");
        return;
    }
    for(std::size_t i = 1; i < cmd.argc; ++i) {
        const int64_t err = user::sys::remove(cmd.args[i]);
        if(err < 0) {
            user::eprintln("rm: {}: {} (err={})", cmd.args[i], err_text(err), err);
        }
    }
}

void run_mv(const parsed_command& cmd) noexcept {
    if(cmd.argc != 3) {
        user::eprintln("usage: mv <old> <new>");
        return;
    }
    const int64_t err = user::sys::rename(cmd.args[1], cmd.args[2]);
    if(err < 0) {
        user::eprintln("mv: {} -> {}: {} (err={})", cmd.args[1], cmd.args[2], err_text(err), err);
    }
}

void run_stat(const parsed_command& cmd) noexcept {
    if(cmd.argc < 2) {
        user::eprintln("usage: stat <path...>");
        return;
    }
    for(std::size_t i = 1; i < cmd.argc; ++i) {
        const std::string_view path = cmd.args[i];
        uapi::stat_info st{};
        const int64_t err = user::sys::stat(path, &st);
        if(err < 0) {
            user::eprintln("stat: {}: {} (err={})", path, err_text(err), err);
            continue;
        }
        std::string_view kind = "file";
        if((st.mode & uapi::MODE_DIR) != 0) {
            kind = "dir";
        } else if((st.id.type & uapi::QID_STREAM) != 0) {
            kind = "stream";
        }
        user::println("  path: {}", path);
        user::println("  name: {}", bounded_cstr(st.name));
        user::println("  type: {}", kind);
        user::println("  size: {}", st.length);
        user::println("  mode: {:#o}", st.mode & uapi::MODE_PERM_MASK);
        user::println("   qid: path={:#x} ver={} type={:#x}",
                      st.id.path,
                      st.id.version,
                      st.id.type);
    }
}

void run_touch(const parsed_command& cmd) noexcept {
    if(cmd.argc < 2) {
        user::eprintln("usage: touch <file...>");
        return;
    }
    for(std::size_t i = 1; i < cmd.argc; ++i) {
        auto fd =
            user::sys::open(cmd.args[i], uapi::O_WRONLY | uapi::O_CREAT, uapi::MODE_DEFAULT_FILE);
        if(!fd.has_value()) {
            user::eprintln("touch: {}: {} (err={})", cmd.args[i], err_text(fd.error()), fd.error());
        }
    }
}

void run_kill(const parsed_command& cmd) noexcept {
    if(cmd.argc != 2) {
        user::eprintln("usage: kill <pid>");
        return;
    }
    const std::optional<uint64_t> pid = ascii::parse_int<uint64_t>(cmd.args[1]);
    if(!pid.has_value()) {
        user::eprintln("usage: kill <pid>");
        return;
    }

    auto proc_fd = user::sys::open_process(*pid);
    if(!proc_fd.has_value()) {
        if(proc_fd.error() == uapi::err::PERM) {
            user::eprintln("shell: kill: pid {} cannot be terminated", *pid);
        } else if(proc_fd.error() == uapi::err::SRCH) {
            user::eprintln("shell: kill: pid {} not found", *pid);
        } else {
            user::eprintln("shell: kill: open_process({}) failed (err={})", *pid, proc_fd.error());
        }
        return;
    }

    const int64_t err = user::sys::kill(proc_fd->get(), -9);
    if(err < 0) {
        user::eprintln("shell: kill: pid {} failed (err={})", *pid, err);
    }
}

void run_poweroff(const parsed_command& cmd) noexcept {
    if(cmd.argc > 1) {
        user::eprintln("usage: poweroff");
        return;
    }
    user::println("shutting down...");
    const int64_t err = user::sys::shutdown(0);
    if(err < 0) {
        user::eprintln("shell: poweroff: no power device attached");
    }
}

[[nodiscard]] bool is_builtin(std::string_view name) noexcept {
    return name == "help" || name == "echo" || name == "pwd" || name == "cd" || name == "ls" ||
           name == "cat" || name == "mkdir" || name == "rm" || name == "mv" || name == "stat" ||
           name == "touch" || name == "kill" || name == "poweroff";
}

void dispatch_builtin(const parsed_command& cmd) noexcept {
    const std::string_view name = cmd.args[0];
    if(name == "help") {
        print_help();
    } else if(name == "echo") {
        run_echo(cmd);
    } else if(name == "pwd") {
        run_pwd(cmd);
    } else if(name == "cd") {
        run_cd(cmd);
    } else if(name == "ls") {
        run_ls(cmd);
    } else if(name == "cat") {
        run_cat(cmd);
    } else if(name == "mkdir") {
        run_mkdir(cmd);
    } else if(name == "rm") {
        run_rm(cmd);
    } else if(name == "mv") {
        run_mv(cmd);
    } else if(name == "stat") {
        run_stat(cmd);
    } else if(name == "touch") {
        run_touch(cmd);
    } else if(name == "kill") {
        run_kill(cmd);
    } else if(name == "poweroff") {
        run_poweroff(cmd);
    }
}

void run_builtin(const parsed_command& cmd) noexcept {
    if(cmd.background) {
        user::eprintln("shell: {}: background '&' is only supported for external programs",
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
        user::eprintln("shell: {}: {} (err={})",
                       *cmd.redirect_out,
                       err_text(out_fd.error()),
                       out_fd.error());
        return;
    }

    auto saved_stdout = user::sys::dup(uapi::STDOUT_FD);
    if(!saved_stdout.has_value()) {
        user::eprintln("shell: dup(stdout) failed (err={})", saved_stdout.error());
        return;
    }

    if(const int64_t err = user::sys::dup2(out_fd->get(), uapi::STDOUT_FD); err < 0) {
        user::eprintln("shell: dup2 failed (err={})", err);
        return;
    }
    out_fd->reset();

    dispatch_builtin(cmd);

    (void)user::sys::dup2(saved_stdout->get(), uapi::STDOUT_FD);
}

void run_program(const parsed_command& cmd) noexcept {
    const std::string_view name = cmd.args[0];

    BasicPath<uapi::PATH_MAX> resolved_path{};
    std::string_view spawn_path = name;
    if(name.find('/') == std::string_view::npos && name != "." && name != "..") {
        const auto joined = BasicPath<uapi::PATH_MAX>{"/bin"}.join_child(name, uapi::NAME_MAX);
        if(!joined.has_value()) {
            user::eprintln("shell: {}: invalid program name", name);
            return;
        }
        resolved_path = *joined;
        spawn_path = resolved_path.view();
    }

    uapi::str_slice argv_slices[uapi::MAX_ARGC]{};
    for(std::size_t i = 0; i < cmd.argc; ++i) {
        argv_slices[i] = uapi::str_slice{
            .ptr = cmd.args[i].data(),
            .len = cmd.args[i].size(),
        };
    }

    user::sys::UniqueFd out_fd{};
    uapi::spawn_fd_map fd_map{};
    if(cmd.redirect_out.has_value()) {
        auto opened = user::sys::open(*cmd.redirect_out,
                                      uapi::O_WRONLY | uapi::O_CREAT | uapi::O_TRUNC,
                                      uapi::MODE_DEFAULT_FILE);
        if(!opened.has_value()) {
            user::eprintln("shell: {}: {} (err={})",
                           *cmd.redirect_out,
                           err_text(opened.error()),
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
        .argc = cmd.argc,
        .fd_map = out_fd ? &fd_map : nullptr,
        .fd_map_count = out_fd ? 1U : 0U,
        .pid_out = &child_pid,
    };

    auto proc_fd = user::sys::spawn(spawn_path, &opts);
    out_fd.reset();

    if(!proc_fd.has_value()) {
        if(proc_fd.error() == uapi::err::NOENT) {
            user::eprintln("shell: {}: command not found (type 'help')", name);
        } else {
            user::eprintln("shell: {}: spawn failed: {} (err={})",
                           name,
                           err_text(proc_fd.error()),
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
        user::eprintln("shell: {}: wait failed (err={})", name, wait_err);
        return;
    }
    if(status.fault_cause != 0) {
        user::eprintln("shell: {} (pid {}) faulted (cause={:#x})",
                       name,
                       child_pid,
                       status.fault_cause);
    } else if(status.code != 0) {
        user::eprintln("shell: {} (pid {}) exited with {}", name, child_pid, status.code);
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
