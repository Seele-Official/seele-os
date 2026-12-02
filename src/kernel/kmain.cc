#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string.h>

#include "char_device.h"
#include "console.h"
#include "hart.h"
#include "linker.h"
#include "panic.h"
#include "riscv.h"
#include "trap.h"
#include "boot/stack.h"
#include "cxx/runtime.h"
#include "drivers/registry.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "platform/device.h"
#include "platform/platform.h"
#include "proc/context.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "proc/user_programs.h"
#include "sched/schedule.h"
#include "sched/switch.h"

#ifndef SEELE_TESTS
#error "SEELE_TESTS is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif

#if SEELE_TESTS
#include "test/ktest.h"
#endif

using namespace riscv;
using namespace riscv::registers;

// Secondaries read this while hart 0 is still booting, before .bss is cleared
// and cxx::init() has run. constinit only guarantees constant initialization;
// it does not choose a section, and a zero-valued constinit object still lands
// in .bss/.sbss with this toolchain. The section attribute is what puts the
// flag in the loaded segment, so its initial value is well defined even if the
// loader does not zero .bss. On QEMU the loader does zero it, so this is belt
// and suspenders, not a fix for an observed failure.
static constinit std::atomic<bool> g_started __attribute__((section(".data"))) = false;

// Called from idle() only after switching to that thread's kernel stack; the
// abandoned boot context must never resume after these pages are released.
static void free_boot_stack() noexcept {
    const Paddr base = vm::k::v2p(vaddr(linker::BOOT_STACK.start + boot::stack_offset(cpuid())));
    const size_t size = boot::stack_size(cpuid());
    for(size_t offset = 0; offset < size; offset += riscv::PGSIZE) {
        phymem::free(base + offset);
    }
}

// First thread entered on each hart. It finishes the boot-to-thread handoff
// and waits for interrupts when no other kernel thread is ready; idle itself
// is not a participant in the ready queue.
[[noreturn]] static void idle() noexcept {
    free_boot_stack();

    // The frame pointer is inside the idle thread's own kernel stack slot; the
    // address is the shared high window, never the boot stack. Logging it
    // makes the switch_context() stack switch visible in a boot log.
    LOG_DEBUG("proc: hart {} idle entered, frame {:#018x}",
              cpuid(),
              to_uint64(vaddr(__builtin_frame_address(0))));

    // sscratch == 0 marks supervisor mode for tvec.S. Clear it defensively
    // before installing stvec and enabling interrupts.
    csrw(sscratch, 0);
    csrw(stimecmp, csrr(time) + 1000000);
    csrw(stvec, reinterpret_cast<uint64_t>(trap::tvec));

    // Trap entry and the first timer deadline must be ready before interrupts
    // can run the scheduler. A ready kernel thread replaces idle; idle resumes
    // only when no other thread is runnable.
    csrs(sie, csr::sie::SEIE | csr::sie::STIE);
    intr_on();
    while(true) {
        riscv::wfi();
    }
}

extern "C" [[noreturn]] void kmain(uint64_t hartid, Paddr dtb) {

    // cpuid was assigned by _entry, before any C++ ran: 0 is the boot hart,
    // the secondaries took the next values from the arrival-order counter.
    // Do not overwrite tp with hartid here -- hartid stays a plain argument
    // because firmware is free to hand out sparse or large ids.
    if(cpuid() == 0) {
        memset(linker::BSS.start, 0, linker::BSS.size());
        cxx::init();
        mycpu()->hartid = hartid;
        mycpu()->trap_scratch.kernel_tp = cpuid();

        // Bind the firmware DTB, bring up the early console if available,
        // enumerate devices, and discover memory/hart topology.
        const platform::Info& plat = platform::init(dtb, hartid);

        LOG_INFO("boot: hart {} cpuid {} dtb {:#018x}", hartid, cpuid(), to_uint64(dtb));
        LOG_DEBUG("boot: sstatus={:#018x}", riscv::csrr(sstatus));
        LOG_DEBUG("boot: timebase={:#x}", plat.timebase_frequency());

        // Build the physical page allocator's free list from platform::MemoryMap.
        // The DTB is recorded in reserved(), so every borrowed string_view stays
        // backed for the kernel's lifetime.
        phymem::init(plat.memory());
        LOG_INFO("phymem: initialized");

        // Build the single shared kernel root page table (direct map, heap
        // arenas, and shared kernel-stack window) and activate it on the boot
        // hart before touching the high-half heap or stack slots.
        vm::k::init(plat.memory(), device::all());
        vm::enable(vm::k::pagetable());

        // Initialize the process table and the single kernel-lifetime system
        // process (PID 0) around the shared kernel root page table; every
        // kernel thread across all harts runs in this process.
        proc::init(vm::k::pagetable());
        mycpu()->idle = proc::kernel_proc()->create_kernel_thread(&idle);

        LOG_DEBUG("boot: satp={:#018x}", riscv::csrr(satp));

        // Probe controllers before devices so device IRQ registration can use
        // the installed external-interrupt controller.
        driver::probe_all(device::all());

#if SEELE_TESTS
        (void)proc::kernel_proc()->spawn_kernel_thread(&ktest::runner_entry);
#else
        // Spawn the embedded user-mode shell process when an interactive
        // character device is attached; an output-only early sink leaves this
        // hart running idle silently. Dropping the returned handle runs the
        // shell detached until its thread exits.
        if(char_device::active() != nullptr) {
            auto shell = proc::spawn_user_program("shell");
            if(!shell.has_value()) {
                SEELE_PANIC("proc: failed to spawn embedded user shell (err={})", shell.error());
            }
        }
#endif

        g_started.store(true, std::memory_order_release);
    } else {
        // Wait until the boot hart has initialized the shared kernel page
        // table, the system process, and drivers, then activate the same kernel
        // root page table and create this hart's idle thread in `kernel_proc()`.
        while(!g_started.load(std::memory_order_acquire)) {}
        mycpu()->hartid = hartid;
        mycpu()->trap_scratch.kernel_tp = cpuid();

        vm::enable(vm::k::pagetable());

        mycpu()->idle = proc::kernel_proc()->create_kernel_thread(&idle);
#if SEELE_TESTS
        (void)proc::kernel_proc()->spawn_kernel_thread(&ktest::worker_entry);
#endif
    }

    SEELE_ASSERT(mycpu()->idle != nullptr, "proc: no idle thread to enter");

    // The idle thread is the first thread this hart runs. Bind it to this hart
    // and mark it Running before the switch so mycpu()->current and thread
    // state match from the moment the hart leaves the boot context. `satp` is
    // already loaded with `vm::k::pagetable()`, matching `kernel_proc()`.
    mycpu()->idle->bind_hart(mycpu(), std::memory_order_relaxed);
    mycpu()->idle->set_state(proc::ThreadState::Running, std::memory_order_release);
    mycpu()->current = mycpu()->idle;

    // The boot context is disposable and never resumed (idle() frees the boot
    // stack pages immediately on entry).
    proc::kernel_context boot_context{};
    sched::switch_context(&boot_context, &mycpu()->idle->context());

    // Reaching here means something switched back to the throwaway boot
    // context. Its stack pages are freed by idle(), so this path is a bug,
    // not a resumable boot path.
    SEELE_UNREACHABLE();
}
