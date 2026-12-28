#include "syscall/dispatch.h"

#include <cstddef>
#include <cstdint>
#include <meta>
#include <type_traits>
#include <utility>

#include "diag/console.h"
#include "diag/panic.h"
#include "uapi/syscall.h"
#include "uapi/syscall_decl.h"
#include "uapi/syscall_table.h"

namespace {

template <typename T>
[[nodiscard]] constexpr T de(uint64_t raw) noexcept {
    if constexpr(uapi::is_user_ptr_type(^^T)) {
        return T{static_cast<uintptr_t>(raw)};
    } else {
        return static_cast<T>(raw);
    }
}

// RISC-V syscall ABI argument registers, in order. Member pointers keep the
// lookup well-defined (no pointer arithmetic across trap_frame fields) and
// fold to fixed offsets because every index is a constant expression.
constexpr uint64_t trap::trap_frame::* SYSCALL_ARG_REGS[] = {
    &trap::trap_frame::a0,
    &trap::trap_frame::a1,
    &trap::trap_frame::a2,
    &trap::trap_frame::a3,
    &trap::trap_frame::a4,
    &trap::trap_frame::a5,
};

// Decode argument registers into the reflected parameter types of `Fn` and
// invoke `[:Fn:]`.
template <std::meta::info Fn>
uint64_t invoke_syscall([[maybe_unused]] const trap::trap_frame* frame) noexcept {
    constexpr auto params = std::define_static_array(std::meta::parameters_of(Fn));
    static_assert(params.size() <= std::extent_v<decltype(SYSCALL_ARG_REGS)>,
                  "syscall: more arguments than argument registers");

    // Zero-argument handlers bind an empty pack and never read `frame`.
    [[maybe_unused]] constexpr auto [... I] = std::make_index_sequence<params.size()>{};
    if constexpr(std::meta::is_void_type(std::meta::return_type_of(Fn))) {
        [:Fn:](de<typename[:std::meta::type_of(params[I]):]>(frame->*SYSCALL_ARG_REGS[I])...);
        return 0;
    } else {
        return static_cast<uint64_t>([:Fn:](
            de<typename[:std::meta::type_of(params[I]):]>(frame->*SYSCALL_ARG_REGS[I])...));
    }
}

}  // namespace

namespace syscall {

void dispatch(trap::trap_frame* frame) noexcept {
    SEELE_ASSERT(frame != nullptr, "syscall::dispatch(nullptr)");

    template for(constexpr uapi::syscall_desc entry: uapi::SYSCALL_TABLE) {
        if(frame->a7 == entry.number) {
            frame->a0 = invoke_syscall<entry.fn>(frame);
            return;
        }
    }

    LOG_WARN("syscall: unknown number {} at sepc={:#018x}", frame->a7, frame->sepc - 4);
    frame->a0 = static_cast<uint64_t>(uapi::err::NOSYS);
}

}  // namespace syscall
