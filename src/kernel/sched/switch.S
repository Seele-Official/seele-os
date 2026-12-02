# Switch kernel execution contexts: save callee-saved state into `from` and
# restore from `to` (declared in sched/switch.h, sched::switch_context()).
#
# a0 = proc::kernel_context* from        (receives ra, sp, s0-s11)
# a1 = const proc::kernel_context* to    (context to resume)
#
# Layout is pinned by static_asserts in proc/context.h:
#
#   0(a0)    ra
#   8(a0)    sp
#   16(a0)   s0
#   ...
#   104(a0)  s11
#
# Only callee-saved integer registers are part of kernel_context. The kernel
# does not use gp (--no-relax-gp), and tp belongs to the hart (dense cpuid), so
# neither is saved or restored. Address-space switching (`satp`) is handled in
# C++ by the scheduler before calling switch_context(), so this routine carries
# no offset coupling to Thread or Process.
    .text
    .globl switch_context
    .type switch_context,@function
switch_context:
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

    ld ra, 0(a1)
    ld sp, 8(a1)
    ld s0, 16(a1)
    ld s1, 24(a1)
    ld s2, 32(a1)
    ld s3, 40(a1)
    ld s4, 48(a1)
    ld s5, 56(a1)
    ld s6, 64(a1)
    ld s7, 72(a1)
    ld s8, 80(a1)
    ld s9, 88(a1)
    ld s10, 96(a1)
    ld s11, 104(a1)
    ret
    .size switch_context, .-switch_context
