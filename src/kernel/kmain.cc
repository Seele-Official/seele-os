#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string.h>

#include "linker.h"
#include "arch/hart.h"
#include "arch/riscv.h"
#include "arch/trap.h"
#include "boot/stack.h"
#include "cxx/runtime.h"
#include "dev/char_device.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "drivers/registry.h"
#include "fs/vfs.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "platform/device.h"
#include "platform/platform.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "proc/user_programs.h"
#include "sched/schedule.h"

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

// Arrival-order counter defined in boot/start.cc and bumped by secondary harts
// in boot/start.S via `amoadd.d` before entering start().
extern "C" uint64_t boot_hart_seq;

// Releasing boot-stack slots past `plat.harts().size()` trusts firmware's FDT
// `/cpus` list to include every hart that will boot. Any extra hart that has
// already passed `_entry` is caught before `phymem::init()`; an unlisted hart
// leaving reset *after* `phymem::init()` cannot be detected before its slot is
// handed to the allocator (the secondary assertion below remains a backstop).
static size_t reserved_boot_stacks(const platform::Info& plat) noexcept {
    const size_t harts = plat.harts().size();
    return harts != 0 ? harts : boot::STACK_COUNT;
}

// Called from idle() only after switching to that thread's kernel stack; the
// abandoned boot context must never resume after these pages are released.
static void free_boot_stack() noexcept {
    const Paddr base = vm::k::v2p(vaddr(linker::BOOT_STACK.start + boot::stack_offset(cpuid())));
    const size_t size = boot::stack_size(cpuid());
    for(size_t offset = 0; offset < size; offset += riscv::PGSIZE) {
        phymem::free(phymem::PageBlock{base + offset, riscv::PGSIZE});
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
    LOG_DEBUG("proc: hart {} idle entered, frame {}", cpuid(), vaddr(__builtin_frame_address(0)));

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

// First runnable kernel thread on the boot hart. Runs with interrupts enabled
// and a real current thread so late initialization (`fs::init()`, initial user
// process startup, or the ktest runner) can use sleepable synchronization
// primitives such as `Mutex` without boot-phase special cases.
static void kernel_init() noexcept {
    intr_on();
    fs::init();

#if SEELE_TESTS
    ktest::runner_entry();
#else
    // Spawn the embedded user-mode shell process when an interactive
    // character device is attached; an output-only early sink leaves this
    // hart running idle silently. Dropping the returned handle runs the
    // shell detached until its thread exits.
    if(dev::active_char() != nullptr) {
        auto shell = proc::spawn_user_program("shell");
        if(!shell.has_value()) {
            SEELE_PANIC("proc: failed to spawn embedded user shell (err={})", shell.error());
        }
    }
#endif
}

extern "C" [[noreturn]] void kmain(uint64_t hartid, Paddr dtb) {

    proc::Thread* idle_thread = nullptr;

    // cpuid was assigned by _entry, before any C++ ran: 0 is the boot hart,
    // the secondaries took the next values from the arrival-order counter.
    // Do not overwrite tp with hartid here -- hartid stays a plain argument
    // because firmware is free to hand out sparse or large ids.
    if(cpuid() == 0) {
        memset(linker::BSS.start, 0, linker::BSS.size());
        cxx::init();
        hart::init(hartid);
        trap::init_hart();

        // Bind the firmware DTB, bring up the early console if available,
        // enumerate devices, and discover memory/hart topology.
        const platform::Info& plat = platform::init(dtb, hartid);

        LOG_INFO("boot: hart {} cpuid {} dtb {}", hartid, cpuid(), dtb);
        LOG_DEBUG("boot: sstatus={:#018x}", riscv::csrr(sstatus));
        LOG_DEBUG("boot: timebase={:#x}", plat.timebase_frequency());

        // Build the physical page allocator's free list from platform::MemoryMap.
        // The DTB is recorded in reserved(), so every borrowed string_view stays
        // backed for the kernel's lifetime. Verify no already-arrived secondary
        // hart claimed a boot stack beyond the prefix we keep reserved.
        static_assert(std::atomic_ref<uint64_t>::is_always_lock_free,
                      "boot_hart_seq read must be lock-free");
        const size_t boot_stack_slots = reserved_boot_stacks(plat);
        const uint64_t arrived_harts =
            std::atomic_ref<uint64_t>{boot_hart_seq}.load(std::memory_order_acquire);
        const uint64_t claimed_slots =
            std::min<uint64_t>(arrived_harts, static_cast<uint64_t>(boot::STACK_COUNT));
        SEELE_ASSERT(claimed_slots <= boot_stack_slots,
                     "boot: {} harts already claimed boot stacks, exceeding FDT count ({})",
                     claimed_slots,
                     boot_stack_slots);
        phymem::init(plat.memory(), boot_stack_slots);
        LOG_INFO("phymem: initialized");

        // Build the single shared kernel root page table (direct map, heap
        // arenas, and shared kernel-stack window) and activate it on the boot
        // hart before touching the high-half heap or stack slots.
        vm::k::init(plat.memory(), platform::devices());
        vm::enable(vm::k::pagetable());

        // Initialize the process table and the single kernel-lifetime system
        // process (PID 0) around the shared kernel root page table; every
        // kernel thread across all harts runs in this process.
        proc::init(vm::k::pagetable());
        idle_thread = proc::kernel_proc()->create_kernel_thread(&idle);

        LOG_DEBUG("boot: satp={:#018x}", riscv::csrr(satp));

        // Probe controllers before devices so device IRQ registration can use
        // the installed external-interrupt controller.
        drivers::probe_all(platform::devices());

        // Defer VFS setup and initial workload launch to a runnable kernel
        // thread so sleepable primitives (`Mutex` / `FsMutex`) always see a
        // real, interrupt-enabled thread context.
        (void)proc::kernel_proc()->spawn_kernel_thread(&kernel_init);
        g_started.store(true, std::memory_order_release);
    } else {
        // Wait until the boot hart has initialized the shared kernel page
        // table, the system process, and drivers, then activate the same kernel
        // root page table and create this hart's idle thread in `kernel_proc()`.
        while(!g_started.load(std::memory_order_acquire)) {}
        const size_t slots = reserved_boot_stacks(platform::info());
        SEELE_ASSERT(cpuid() < slots,
                     "boot: cpuid {} exceeds reserved boot stacks ({})",
                     cpuid(),
                     slots);
        hart::init(hartid);
        trap::init_hart();

        vm::enable(vm::k::pagetable());

        idle_thread = proc::kernel_proc()->create_kernel_thread(&idle);
#if SEELE_TESTS
        (void)proc::kernel_proc()->spawn_kernel_thread(&ktest::worker_entry);
#endif
    }

    sched::start_hart(idle_thread);
}
