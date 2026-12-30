#include "boot/stack.h"

    # Pure S-mode entry points entered from OpenSBI.
    #
    # Coldboot enters _entry at 0x8020_0000 with a0 = boot_hartid and
    # a1 = DTB physical address. Secondary harts enter _secondary_entry via
    # SBI HSM hart_start() with a0 = hartid and a1 = opaque = cpuid.
    #
    # This is the only code in the kernel that runs without a stack, and it is
    # assembly on purpose: the compiler is free to emit a prologue for a C++
    # function (-fno-omit-frame-pointer makes it do so even for a leaf), so
    # "does not use the stack" is not something C++ can promise.
    .section .text.boot,"ax",@progbits
    .globl _entry
    .type _entry,@function
_entry:
    # Coldboot hart: cpuid 0, large stack. Preserve a0 (hartid) and a1 (dtb).
    li tp, 0
    la sp, boot_stacks
    li t0, SEELE_BOOT_STACK_SIZE
    add sp, sp, t0

    # Clear ra and s0 so early-boot stacktrace unwinding terminates cleanly
    # instead of following whatever values OpenSBI left in those registers.
    li ra, 0
    li s0, 0

    # boot_entry() never returns. tail keeps the pc-relative jump in range
    # even if the kernel image grows beyond the +/-1 MiB reach of a plain `j`.
    tail boot_entry

    .size _entry, .-_entry

    .globl _secondary_entry
    .type _secondary_entry,@function
_secondary_entry:
    # Secondary hart: a0 = hartid, a1 = opaque = cpuid (1..SEELE_MAX_HARTS-1).
    # Park if cpuid is 0 (owned by the boot hart) or outside the pool bounds.
    beqz a1, .Lpark
    li t0, SEELE_MAX_HARTS
    bgeu a1, t0, .Lpark

    # sp = boot_stacks
    #      + SEELE_BOOT_STACK_SIZE
    #      + cpuid * SEELE_SECONDARY_STACK_SIZE
    #    = boot_stacks + boot::stack_offset(cpuid) + boot::stack_size(cpuid)
    la sp, boot_stacks
    li t0, SEELE_BOOT_STACK_SIZE
    add sp, sp, t0
    li t0, SEELE_SECONDARY_STACK_SIZE
    mul t1, a1, t0
    add sp, sp, t1

    mv tp, a1
    li ra, 0
    li s0, 0
    tail secondary_entry

.Lpark:
    wfi
    j .Lpark

    .size _secondary_entry, .-_secondary_entry
