// RISC-V U-mode `extern "C"` syscall stubs generated from `uapi::SYSCALL_TABLE`.
//
// Under the RV64 LP64D calling convention, up to 6 register-width scalar or
// pointer arguments arrive in `a0..a5`, the return value leaves in `a0`, and
// `a7` is caller-saved. That matches the kernel `ecall` ABI directly, so each
// `sys_*` symbol is a leaf stub in its own `.text.<name>` section (allowing
// `--gc-sections` to drop unused stubs per user binary).

#include "uapi/syscall_table.h"

namespace user::sys::detail {

// Emits one `.text.<fn>` stub per entry in `uapi::SYSCALL_TABLE`. External
// linkage forces emission into `syscall.cc.o` without `SHF_GNU_RETAIN`, so
// `--gc-sections` discards this wrapper from linked user executables.
void emit_syscall_stubs() noexcept {
    template for(constexpr auto entry: uapi::SYSCALL_TABLE) {
        if constexpr(entry.IS_NORETURN) {
            asm volatile(
                ".pushsection .text.%0,\"ax\",@progbits\n"
                ".align 1\n"
                ".globl %0\n"
                ".type %0, @function\n"
                "%0:\n"
                "    li a7, %1\n"
                "    ecall\n"
                "1:  j 1b\n"
                ".size %0, .-%0\n"
                ".popsection\n"
                :
                : "s"(entry.FN), "i"(entry.NUMBER));
        } else {
            asm volatile(
                ".pushsection .text.%0,\"ax\",@progbits\n"
                ".align 1\n"
                ".globl %0\n"
                ".type %0, @function\n"
                "%0:\n"
                "    li a7, %1\n"
                "    ecall\n"
                "    ret\n"
                ".size %0, .-%0\n"
                ".popsection\n"
                :
                : "s"(entry.FN), "i"(entry.NUMBER));
        }
    }
}

}  // namespace user::sys::detail
