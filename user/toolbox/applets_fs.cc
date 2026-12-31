// Filesystem applets for the `/bin/toolbox` multi-call program: echo, pwd, ls,
// cat, mkdir, rm, mv, stat, and touch.
//
// Behavior and output formats are ported from the former shell builtins, with
// two differences: every applet returns an exit status (0 success, 1 usage or
// tool error), and diagnostics name the applet instead of the shell.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "applet.h"
#include "crt/err.h"
#include "crt/io.h"
#include "crt/syscall.h"
#include "uapi/syscall.h"

namespace {

template <std::size_t N>
[[nodiscard]] std::string_view bounded_cstr(const char (&buf)[N]) noexcept {
    std::size_t len = 0;
    while(len < N && buf[len] != '\0') {
        ++len;
    }
    return std::string_view{buf, len};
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

}  // namespace

namespace toolbox {

int applet_echo(applet_args args) noexcept {
    user::FdSink out{uapi::STDOUT_FD};
    for(std::size_t i = 1; i < args.size(); ++i) {
        if(i > 1) {
            out.putc(' ');
        }
        out.write(args[i]);
    }
    out.putc('\n');
    return 0;
}

int applet_pwd(applet_args args) noexcept {
    if(args.size() > 1) {
        user::eprintln("usage: pwd");
        return 1;
    }
    char buf[uapi::PATH_MAX + 1]{};
    const int64_t len = user::sys::getcwd(buf, sizeof(buf));
    if(len <= 0) {
        user::eprintln("pwd: {} (err={})", user::err_text(len), len);
        return 1;
    }
    user::println("{}", std::string_view{buf, static_cast<std::size_t>(len - 1)});
    return 0;
}

int applet_ls(applet_args args) noexcept {
    if(args.size() > 2) {
        user::eprintln("usage: ls [path]");
        return 1;
    }
    const std::string_view target = args.size() == 2 ? args[1] : std::string_view{"."};

    uapi::stat_info st{};
    if(const int64_t err = user::sys::stat(target, &st); err < 0) {
        user::eprintln("ls: {}: {} (err={})", target, user::err_text(err), err);
        return 1;
    }

    if((st.mode & uapi::MODE_DIR) == 0) {
        print_ls_entry(target, st);
        return 0;
    }

    auto fd = user::sys::open(target, uapi::O_RDONLY);
    if(!fd.has_value()) {
        user::eprintln("ls: {}: {} (err={})", target, user::err_text(fd.error()), fd.error());
        return 1;
    }

    constexpr std::size_t BATCH = 16;
    uapi::dir_entry entries[BATCH]{};
    while(true) {
        const int64_t count = user::sys::readdir(fd->get(), entries, BATCH);
        if(count < 0) {
            user::eprintln("ls: {}: {} (err={})", target, user::err_text(count), count);
            return 1;
        }
        if(count == 0) {
            break;
        }
        for(int64_t i = 0; i < count; ++i) {
            print_ls_entry(bounded_cstr(entries[i].name), entries[i]);
        }
    }
    return 0;
}

int applet_cat(applet_args args) noexcept {
    if(args.size() < 2) {
        user::eprintln("usage: cat <file...>");
        return 1;
    }

    char buf[256]{};
    bool failed = false;
    for(std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view path = args[i];
        auto fd = user::sys::open(path, uapi::O_RDONLY);
        if(!fd.has_value()) {
            user::eprintln("cat: {}: {} (err={})", path, user::err_text(fd.error()), fd.error());
            failed = true;
            continue;
        }
        while(true) {
            const int64_t n = user::sys::read(fd->get(), buf, sizeof(buf));
            if(n < 0) {
                user::eprintln("cat: {}: {} (err={})", path, user::err_text(n), n);
                failed = true;
                break;
            }
            if(n == 0) {
                break;
            }
            user::write_all(uapi::STDOUT_FD, std::string_view{buf, static_cast<std::size_t>(n)});
        }
    }
    return failed ? 1 : 0;
}

int applet_mkdir(applet_args args) noexcept {
    if(args.size() < 2) {
        user::eprintln("usage: mkdir <dir...>");
        return 1;
    }
    bool failed = false;
    for(std::size_t i = 1; i < args.size(); ++i) {
        const int64_t err = user::sys::mkdir(args[i], uapi::MODE_DEFAULT_DIR);
        if(err < 0) {
            user::eprintln("mkdir: {}: {} (err={})", args[i], user::err_text(err), err);
            failed = true;
        }
    }
    return failed ? 1 : 0;
}

int applet_rm(applet_args args) noexcept {
    if(args.size() < 2) {
        user::eprintln("usage: rm <path...>");
        return 1;
    }
    bool failed = false;
    for(std::size_t i = 1; i < args.size(); ++i) {
        const int64_t err = user::sys::remove(args[i]);
        if(err < 0) {
            user::eprintln("rm: {}: {} (err={})", args[i], user::err_text(err), err);
            failed = true;
        }
    }
    return failed ? 1 : 0;
}

int applet_mv(applet_args args) noexcept {
    if(args.size() != 3) {
        user::eprintln("usage: mv <old> <new>");
        return 1;
    }
    const int64_t err = user::sys::rename(args[1], args[2]);
    if(err < 0) {
        user::eprintln("mv: {} -> {}: {} (err={})", args[1], args[2], user::err_text(err), err);
        return 1;
    }
    return 0;
}

int applet_stat(applet_args args) noexcept {
    if(args.size() < 2) {
        user::eprintln("usage: stat <path...>");
        return 1;
    }
    bool failed = false;
    for(std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view path = args[i];
        uapi::stat_info st{};
        const int64_t err = user::sys::stat(path, &st);
        if(err < 0) {
            user::eprintln("stat: {}: {} (err={})", path, user::err_text(err), err);
            failed = true;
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
    return failed ? 1 : 0;
}

int applet_touch(applet_args args) noexcept {
    if(args.size() < 2) {
        user::eprintln("usage: touch <file...>");
        return 1;
    }
    bool failed = false;
    for(std::size_t i = 1; i < args.size(); ++i) {
        auto fd = user::sys::open(args[i], uapi::O_WRONLY | uapi::O_CREAT, uapi::MODE_DEFAULT_FILE);
        if(!fd.has_value()) {
            user::eprintln("touch: {}: {} (err={})",
                           args[i],
                           user::err_text(fd.error()),
                           fd.error());
            failed = true;
        }
    }
    return failed ? 1 : 0;
}

}  // namespace toolbox
