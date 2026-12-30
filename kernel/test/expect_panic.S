# Minimal setjmp/longjmp for KTEST_EXPECT_PANIC on RV64GC.
#
# Saves and restores only callee-saved integer registers (ra, sp, s0-s11),
# mirroring sched/switch.S:
#
#   0(a0)    ra
#   8(a0)    sp
#   16(a0)   s0
#   ...
#   104(a0)  s11
#
# The kernel does not use gp (--no-relax-gp), and tp belongs to the hart
# (dense cpuid), so neither is saved or restored.
    .text
    .globl ktest_setjmp
    .type ktest_setjmp,@function
ktest_setjmp:
    sd ra, 0(a0)
    sd sp, 8(a0)
    sd s0, 16(a0)
    sd s1, 24(a0)
    sd s2, 32(a0)
    sd s3, 40(a0)
    sd s4, 48(a0)
    sd s5, 56(a0)
    sd s6, 64(a0)
    sd s7, 72(a0)
    sd s8, 80(a0)
    sd s9, 88(a0)
    sd s10, 96(a0)
    sd s11, 104(a0)
    li a0, 0
    ret
    .size ktest_setjmp, .-ktest_setjmp

    .globl ktest_longjmp
    .type ktest_longjmp,@function
ktest_longjmp:
    ld ra, 0(a0)
    ld sp, 8(a0)
    ld s0, 16(a0)
    ld s1, 24(a0)
    ld s2, 32(a0)
    ld s3, 40(a0)
    ld s4, 48(a0)
    ld s5, 56(a0)
    ld s6, 64(a0)
    ld s7, 72(a0)
    ld s8, 80(a0)
    ld s9, 88(a0)
    ld s10, 96(a0)
    ld s11, 104(a0)
    mv a0, a1
    bnez a0, 1f
    li a0, 1
1:
    ret
    .size ktest_longjmp, .-ktest_longjmp
