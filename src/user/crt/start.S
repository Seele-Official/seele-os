# User-space entry point for seele-os executables.
#
# The kernel ELF loader maps PT_LOAD segments (zeroing .bss), maps the initial
# 16-byte aligned user stack with `[argc, argv[0..argc-1], nullptr]` at `sp`
# followed above by NUL-terminated argument strings, and enters `_start` in
# U-mode via `sret`. Clear `s0` to terminate frame-pointer walks cleanly, pass
# `(argc, argv)` in `(a0, a1)`, and transfer to C++ `__user_start`.

.section .text.start,"ax",@progbits
.globl _start
.type _start,@function
_start:
    mv s0, zero
    ld a0, 0(sp)
    addi a1, sp, 8
    call __user_start
1:
    j 1b
    .size _start, .-_start
