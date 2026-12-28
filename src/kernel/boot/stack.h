#pragma once

// Per-hart boot stack layout, shared by the assembly entry stub and C++.
//
// OpenSBI enters the coldboot hart at _entry (start.S) in S-mode with
// a0 = boot_hartid and a1 = DTB physical address; _entry assigns tp = 0 and the
// large boot stack (SEELE_BOOT_STACK_SIZE), because the boot hart runs the
// whole boot path: cxx::init, FDT parsing, early console and driver probing.
// Secondary harts are brought up via SBI HSM at _secondary_entry (start.S) in
// S-mode with a0 = hartid and a1 = cpuid (opaque), receiving their small stack
// (SEELE_SECONDARY_STACK_SIZE) and tp = cpuid.
//
// _entry and _secondary_entry are the only code that runs before a stack
// exists. The stacks are members of one C++ object (boot_stacks in start.cc),
// not separate objects, so the compiler and the assembler cannot disagree about
// their offsets. Every stack is page aligned and a page multiple, which is what
// lets vm::k::init() map the pool in the identity map as one run and lets each
// hart later free its own slice page by page (kmain.cc: free_boot_stack())
// without a page being shared with its neighbour. Thread stacks are separate:
// each thread gets its own slot in the shared kernel-stack window, and kernel
// threads across every hart belong to the single system process.
//
// The pool covers every possible cpuid, so the number of slots is exactly
// MAX_HARTS in hart.h -- there is no separate "how many boot stacks" knob. One
// number sizes PerHart<T> and the pool, so they cannot disagree; start.cc
// static_asserts the equality as a safety net.
//
// The three sizes below are build parameters passed as -D by CMakeLists.txt
// ("Kernel build parameters"), not source constants: the pool is this kernel's
// biggest static object, so a board port or a smaller build tunes it on the
// configure command line. They are guarded here rather than defaulted, because a
// build that forgot a -D would otherwise lay the pool out with numbers the
// assembly entry stub and boot::stack_offset() do not share.
#ifndef SEELE_BOOT_STACK_SIZE
#error "SEELE_BOOT_STACK_SIZE is not defined: build through CMake (see CMakeLists.txt)"
#endif
#ifndef SEELE_SECONDARY_STACK_SIZE
#error "SEELE_SECONDARY_STACK_SIZE is not defined: build through CMake (see CMakeLists.txt)"
#endif
#ifndef SEELE_MAX_HARTS
#error "SEELE_MAX_HARTS is not defined: build through CMake (see CMakeLists.txt)"
#endif

#ifdef __cplusplus
#include <cstddef>

#include "arch/hart.h"

// SBI HSM secondary hart entry point in start.S. kmain.cc passes its physical
// address to sbi::hsm::hart_start().
extern "C" void _secondary_entry();

namespace boot {

constexpr std::size_t STACK_COUNT = MAX_HARTS;
constexpr std::size_t BOOT_STACK_SIZE = SEELE_BOOT_STACK_SIZE;
constexpr std::size_t SECONDARY_STACK_SIZE = SEELE_SECONDARY_STACK_SIZE;

// Total byte size covered by the first `hart_count` boot stack slots (the boot
// hart's large stack followed by `hart_count - 1` secondary stacks).
// Precondition: `hart_count <= STACK_COUNT`.
constexpr std::size_t pool_size(std::size_t hart_count) noexcept {
    if(hart_count == 0) {
        return 0;
    }
    return BOOT_STACK_SIZE + (hart_count - 1) * SECONDARY_STACK_SIZE;
}

constexpr std::size_t POOL_SIZE = pool_size(STACK_COUNT);

// Byte offset of stack `index` from the base of boot_stacks, and its size.
// Index 0 is the boot hart's stack; 1..STACK_COUNT-1 are the secondary stacks
// in cpuid order. These definitions mirror the boot_stack_pool object in start.cc;
// the static_asserts there keep the two in sync.
constexpr std::size_t stack_offset(std::size_t index) noexcept {
    if(index == 0) {
        return 0;
    }
    return BOOT_STACK_SIZE + (index - 1) * SECONDARY_STACK_SIZE;
}

constexpr std::size_t stack_size(std::size_t index) noexcept {
    return index == 0 ? BOOT_STACK_SIZE : SECONDARY_STACK_SIZE;
}

}  // namespace boot
#endif
