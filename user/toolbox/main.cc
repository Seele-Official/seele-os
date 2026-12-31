// BusyBox-style `/bin/toolbox` multi-call program for seele-os.
//
// BusyBox argv[0] dispatch: when the basename of argv[0] names an applet, that
// applet runs with the original argument vector (so hard links or symlinks such
// as `/bin/echo` work). Otherwise argv[1] names the applet and receives
// argv[1..], so `toolbox ls /tmp` runs `ls` with operands from `/tmp` onward.
// Invoked without an applet, or with `--help`, it prints the applet list.

#include <cstddef>
#include <span>
#include <string_view>

#include "applet.h"
#include "crt/io.h"
#include "uapi/syscall.h"

namespace {

constexpr toolbox::applet APPLETS[] = {
    {"help",     "",            "show this list",                       toolbox::applet_help    },
    {"echo",     "[args...]",   "print arguments",                      toolbox::applet_echo    },
    {"pwd",      "",            "print working directory",              toolbox::applet_pwd     },
    {"ls",       "[path]",      "list directory or file (default '.')", toolbox::applet_ls      },
    {"cat",      "<file...>",   "print file contents",                  toolbox::applet_cat     },
    {"mkdir",    "<dir...>",    "create directory",                     toolbox::applet_mkdir   },
    {"rm",       "<path...>",   "remove file or empty directory",       toolbox::applet_rm      },
    {"mv",       "<old> <new>", "rename within same directory",         toolbox::applet_mv      },
    {"stat",     "<path...>",   "show file or directory metadata",      toolbox::applet_stat    },
    {"touch",    "<file...>",   "create empty file if missing",         toolbox::applet_touch   },
    {"kill",     "<pid>",       "terminate user process <pid>",         toolbox::applet_kill    },
    {"poweroff", "",            "shut down the system",                 toolbox::applet_poweroff},
    {"ps",       "",            "list live processes",                  toolbox::applet_ps      },
};

// Return the component of `path` after its last '/', or `path` itself when it
// contains no '/'. Built by hand rather than with `string_view::substr()` to
// avoid pulling `std::terminate()` into freestanding builds.
[[nodiscard]] std::string_view basename_of(std::string_view path) noexcept {
    for(std::size_t i = path.size(); i > 0; --i) {
        if(path[i - 1] == '/') {
            return std::string_view{path.data() + i, path.size() - i};
        }
    }
    return path;
}

[[nodiscard]] const toolbox::applet* find_applet(std::string_view name) noexcept {
    for(const toolbox::applet& entry: toolbox::applet_table()) {
        if(entry.name == name) {
            return &entry;
        }
    }
    return nullptr;
}

void print_help() noexcept {
    user::println("usage: toolbox <applet> [args...]");
    user::println("applets:");
    for(const toolbox::applet& entry: toolbox::applet_table()) {
        user::println("  {:<10} {:<14} {}", entry.name, entry.usage, entry.summary);
    }
}

}  // namespace

namespace toolbox {

std::span<const applet> applet_table() noexcept {
    return APPLETS;
}

int applet_help(applet_args args) noexcept {
    (void)args;
    print_help();
    return 0;
}

}  // namespace toolbox

int main(int argc, char** argv) {
    const std::size_t arg_count = argc > 0 ? static_cast<std::size_t>(argc) : 0;
    if(arg_count > uapi::MAX_ARGC) {
        user::eprintln("toolbox: too many arguments (max {})", uapi::MAX_ARGC);
        return 1;
    }

    std::string_view args[uapi::MAX_ARGC]{};
    for(std::size_t i = 0; i < arg_count; ++i) {
        const char* const text = argv != nullptr ? argv[i] : nullptr;
        args[i] = text != nullptr ? std::string_view{text} : std::string_view{};
    }
    const toolbox::applet_args all_args{args, arg_count};

    if(arg_count >= 1) {
        if(const toolbox::applet* entry = find_applet(basename_of(all_args[0])); entry != nullptr) {
            return entry->run(all_args);
        }
    }

    if(arg_count >= 2) {
        const std::string_view requested = all_args[1];
        if(requested == "--help") {
            return toolbox::applet_help(toolbox::applet_args{});
        }
        if(const toolbox::applet* entry = find_applet(requested); entry != nullptr) {
            return entry->run(all_args.subspan(1));
        }
        user::eprintln("toolbox: applet '{}' not found", requested);
        return 1;
    }

    return toolbox::applet_help(toolbox::applet_args{});
}
