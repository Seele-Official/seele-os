#pragma once

// Heterogeneous compile-time association table binding each `extern "C"`
// syscall declaration (`src/uapi/syscall_decl.h`) to its syscall number
// (`src/uapi/syscall.h`).
//
// Consumers expand `uapi::SYSCALL_TABLE` via C++26 `template for`:
//   - `src/kernel/proc/syscall.cc` dispatches `frame->a7` and unpacks `a0..a5`
//     strictly according to each declaration's C signature.
//   - `src/user/crt/syscall.cc` emits the matching RV64 U-mode `ecall` stubs.

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>

#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"

namespace uapi {

namespace detail {

template <typename T>
struct is_user_ptr : std::false_type {};

#ifdef SEELE_KERNEL
template <typename T>
struct is_user_ptr<UserPtr<T>> : std::true_type {};
#endif

template <typename T>
inline constexpr bool is_user_ptr_v = is_user_ptr<T>::value;

// A valid syscall register argument fits in one RV64 general-purpose register
// (`a0..a5`) with no floating-point or aggregate ABI conventions. `bool` is
// excluded to keep wire representations explicit integers.
template <typename T>
concept syscall_reg_arg = !std::same_as<std::remove_cv_t<T>, bool> &&
                          (std::is_integral_v<T> || std::is_enum_v<T> || std::is_pointer_v<T> ||
                           is_user_ptr_v<std::remove_cv_t<T>>) &&
                          sizeof(T) <= sizeof(uint64_t);

template <typename T>
concept syscall_reg_ret = std::same_as<T, void> || syscall_reg_arg<T>;

template <typename FnPtr>
struct syscall_traits {
    static constexpr bool valid = false;
};

template <typename Ret, typename... Args>
struct syscall_traits<Ret (*)(Args...) noexcept> {
    using return_type = Ret;
    static constexpr size_t arity = sizeof...(Args);
    static constexpr bool valid =
        (arity <= 6) && syscall_reg_ret<Ret> && (syscall_reg_arg<Args> && ...);
};

template <auto A, auto B>
struct same_nttp : std::false_type {};

template <auto A>
struct same_nttp<A, A> : std::true_type {};

template <auto A, auto B>
inline constexpr bool same_fn_v = same_nttp<A, B>::value;

template <typename... Entries>
inline constexpr bool has_unique_entries_v = true;

template <typename Head, typename... Tail>
inline constexpr bool has_unique_entries_v<Head, Tail...> =
    ((!same_fn_v<Head::FN, Tail::FN> && Head::NUMBER != Tail::NUMBER) && ...) &&
    has_unique_entries_v<Tail...>;

template <typename... Entries>
constexpr bool has_unique_entries(const std::tuple<Entries...>&) noexcept {
    return has_unique_entries_v<Entries...>;
}

}  // namespace detail

template <uint64_t Number, auto Fn, bool Noreturn = false>
struct syscall_entry {
    using fn_type = decltype(Fn);
    using traits = detail::syscall_traits<fn_type>;

    static_assert(
        traits::valid,
        "syscall_entry: function must be noexcept, take <= 6 register-width " "scalar/pointer args, and return void or a register-width scalar/pointer");
    static_assert(!Noreturn || std::same_as<typename traits::return_type, void>,
                  "syscall_entry: noreturn syscall must return void");

    static constexpr uint64_t NUMBER = Number;
    static constexpr auto FN = Fn;
    static constexpr bool IS_NORETURN = Noreturn;
    static constexpr size_t ARITY = traits::arity;
};

inline constexpr auto SYSCALL_TABLE = std::tuple{
    syscall_entry<sys::READ, &sys_read>{},
    syscall_entry<sys::WRITE, &sys_write>{},
    syscall_entry<sys::EXIT, &sys_exit, true>{},
    syscall_entry<sys::EXIT_GROUP, &sys_exit_group, true>{},
    syscall_entry<sys::SCHED_YIELD, &sys_sched_yield>{},
    syscall_entry<sys::GETPID, &sys_getpid>{},
    syscall_entry<sys::GETTID, &sys_gettid>{},
    syscall_entry<sys::SHUTDOWN, &sys_shutdown>{},
    syscall_entry<sys::CLOSE, &sys_close>{},
    syscall_entry<sys::SPAWN, &sys_spawn>{},
    syscall_entry<sys::OPEN_PROCESS, &sys_open_process>{},
    syscall_entry<sys::WAIT, &sys_wait>{},
    syscall_entry<sys::KILL, &sys_kill>{},
    syscall_entry<sys::THREAD_CREATE, &sys_thread_create>{},
    syscall_entry<sys::PROC_LIST, &sys_proc_list>{},
};

static_assert(detail::has_unique_entries(SYSCALL_TABLE),
              "SYSCALL_TABLE: duplicate syscall number or function entry");

}  // namespace uapi
