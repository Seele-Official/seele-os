#pragma once

// Shared declarations for the `/bin/toolbox` multi-call user program: the
// applet entry point signature, the applet descriptor table, and every applet
// implementation. `main.cc` owns the table, dispatch, and `help`; filesystem
// applets live in `applets_fs.cc` and process applets in `applets_proc.cc`.

#include <span>
#include <string_view>

namespace toolbox {

// Argument vector handed to an applet. `args[0]` is the invoked applet name and
// `args[1..]` are its operands, so applets count arguments like `main()`.
using applet_args = std::span<const std::string_view>;

// Applet entry point. Returns the process exit status: 0 on success and 1 on
// usage or tool errors. Diagnostics go to stderr; output goes to stdout.
using applet_fn = int (*)(applet_args args) noexcept;

// One applet: its dispatch name, the operand synopsis shown by `help` (empty
// when the applet takes none), a one-line summary, and its entry point.
struct applet {
    std::string_view name;
    std::string_view usage;
    std::string_view summary;
    applet_fn run;
};

// Complete applet table in `help` order. Defined in `main.cc` and shared by
// dispatch and the `help` applet so the two never drift apart.
[[nodiscard]] std::span<const applet> applet_table() noexcept;

// Print the applet list and return 0.
int applet_help(applet_args args) noexcept;

// Filesystem applets (`applets_fs.cc`).
int applet_echo(applet_args args) noexcept;
int applet_pwd(applet_args args) noexcept;
int applet_ls(applet_args args) noexcept;
int applet_cat(applet_args args) noexcept;
int applet_mkdir(applet_args args) noexcept;
int applet_rm(applet_args args) noexcept;
int applet_mv(applet_args args) noexcept;
int applet_stat(applet_args args) noexcept;
int applet_touch(applet_args args) noexcept;

// Process and system applets (`applets_proc.cc`).
int applet_kill(applet_args args) noexcept;
int applet_poweroff(applet_args args) noexcept;
int applet_ps(applet_args args) noexcept;

}  // namespace toolbox
