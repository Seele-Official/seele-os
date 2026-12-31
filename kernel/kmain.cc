#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <string.h>

#include "linker.h"
#include "arch/hart.h"
#include "arch/riscv.h"
#include "arch/sbi/sbi.h"
#include "arch/timer.h"
#include "arch/trap.h"
#include "boot/stack.h"
#include "cxx/runtime.h"
#include "dev/char_registry.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "drivers/registry.h"
#include "fs/vfs.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "platform/device.h"
#include "platform/platform.h"
#include "proc/exec.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"
#include "util/unique_ptr.h"

#ifndef SEELE_TESTS
#error "SEELE_TESTS is not defined: build the kernel through CMake (see CMakeLists.txt)"
#endif

#if SEELE_TESTS
#include "test/ktest.h"
#endif

using namespace riscv;
using namespace riscv::registers;

// Count how many harts will boot: the boot hart plus every discovered hart
// whose hartid differs from `boot_hartid()`, capped at `boot::STACK_COUNT`.
static size_t reserved_boot_stacks(const platform::Info& plat) noexcept {
    size_t count = 1;
    for(const platform::hart_desc& h: plat.harts()) {
        if(h.hartid != plat.boot_hartid()) {
            ++count;
        }
    }
    return std::min(count, boot::STACK_COUNT);
}

// Enable hardware PTE A/D bit updates (Svadu / menvcfg.ADUE) on the current
// hart via SBI v3.0 FWFT. PTE_AD_HW_UPDATING is per-hart, so both the boot
// hart and every secondary hart must call this before enabling Sv39.
static void enable_adue() noexcept {
    SEELE_ASSERT(sbi::base::probe_extension(sbi::eid::FWFT),
                 "boot: SBI FWFT extension required to enable Svadu (menvcfg.ADUE)");
    const sbi::Result<void> res =
        sbi::fwft::set(sbi::FwftFeature::PteAdHwUpdating, 1, sbi::FwftFlags::None);
    SEELE_ASSERT(res.has_value(),
                 "boot: failed to enable Svadu (menvcfg.ADUE) on cpuid {} (err={})",
                 cpuid(),
                 res.error());
}

// Launch secondary harts via SBI HSM after all shared kernel state (FDT,
// phymem, shared kernel page table, system process, drivers, and `kernel_init`)
// has been initialized.
static void start_secondary_harts(const platform::Info& plat,
                                  uint64_t boot_hartid,
                                  size_t boot_stack_slots) noexcept {
    if(boot_stack_slots <= 1) {
        return;
    }

    SEELE_ASSERT(sbi::base::probe_extension(sbi::eid::HSM),
                 "boot: SBI HSM extension required to start secondary harts");
    SEELE_ASSERT(sbi::base::probe_extension(sbi::eid::IPI),
                 "boot: SBI IPI extension required for cross-hart wakeup IPIs");

    const Paddr secondary_pa = vm::k::v2p(vaddr(reinterpret_cast<uintptr_t>(&_secondary_entry)));
    uint64_t next_cpuid = 1;
    for(const platform::hart_desc& h: plat.harts()) {
        if(h.hartid == boot_hartid) {
            continue;
        }
        if(next_cpuid >= boot_stack_slots) {
            break;
        }
        const sbi::Result<void> res = sbi::hsm::hart_start(h.hartid, secondary_pa, next_cpuid);
        SEELE_ASSERT(res.has_value(),
                     "boot: sbi::hsm::hart_start failed for hart {} (err={})",
                     h.hartid,
                     res.error());
        ++next_cpuid;
    }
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
    timer::arm_next();
    csrw(stvec, reinterpret_cast<uint64_t>(trap::tvec));

    // Trap entry and the first timer deadline must be ready before interrupts
    // can run the scheduler. A ready kernel thread replaces idle; idle resumes
    // only when no other thread is runnable.
    csrs(sie, csr::sie::SSIE | csr::sie::SEIE | csr::sie::STIE);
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
    // Start `/sbin/init` unconditionally. Init inherits console stdio when an
    // interactive character device is attached and `make_console_stdio_fds()`
    // succeeds; otherwise it starts with an empty FdTable and logs a warning.
    // Init then spawns and supervises `/bin/sh`; dropping the returned handle
    // runs it detached until exit.
    UniquePtr<proc::FdTable> stdio_fds;
    if(dev::active_char() == nullptr) {
        LOG_WARN("proc: /sbin/init has no console device; starting with empty fds");
        stdio_fds = make_unique<proc::FdTable>();
    } else {
        auto console_fds = proc::make_console_stdio_fds();
        if(console_fds.has_value()) {
            stdio_fds = std::move(*console_fds);
        } else {
            LOG_WARN("proc: /sbin/init console stdio failed (err={}); starting with empty fds",
                     console_fds.error());
            stdio_fds = make_unique<proc::FdTable>();
        }
    }
    const std::string_view argv[] = {"/sbin/init"};
    auto init = proc::spawn_user_program("/sbin/init", argv, std::move(stdio_fds));
    SEELE_ASSERT(init.has_value(), "proc: failed to spawn /sbin/init (err={})", init.error());
#endif
}

extern "C" [[noreturn]] void kmain(uint64_t hartid, Paddr dtb) {
    // `_entry` assigns cpuid 0 to the coldboot hart and keeps hardware hartid
    // in `a0`. Do not overwrite `tp` with `hartid`: firmware may hand out
    // sparse or large hartids.
    memset(linker::BSS.start, 0, linker::BSS.size());
    cxx::init();
    hart::init(hartid);
    trap::init_hart();

    // Bind the firmware DTB, bring up the early console if available,
    // enumerate devices, and discover memory/hart topology.
    const platform::Info& plat = platform::init(dtb, hartid);
    SEELE_ASSERT(cpuid() == 0, "boot: kmain entered with non-zero cpuid {}", cpuid());

    enable_adue();
    timer::init(plat.has_sstc());

    const sbi::SpecVersion sbi_ver = sbi::base::spec_version();
    LOG_INFO("boot: hart {} cpuid {} dtb {} sbi {}.{} sstc={}",
             hartid,
             cpuid(),
             dtb,
             sbi_ver.major,
             sbi_ver.minor,
             timer::using_sstc());
    LOG_DEBUG("boot: sstatus={:#018x}", riscv::csrr(sstatus));
    LOG_DEBUG("boot: timebase={:#x}", plat.timebase_frequency());

    // Build the physical page allocator's free list from platform::MemoryMap.
    // The DTB is recorded in reserved(), so every borrowed string_view stays
    // backed for the kernel's lifetime.
    const size_t boot_stack_slots = reserved_boot_stacks(plat);
    phymem::init(plat.memory(), boot_stack_slots);
    LOG_INFO("phymem: initialized");

    // Build the single shared kernel root page table (direct map, heap arenas,
    // and shared kernel-stack window) and activate it on the boot hart before
    // touching the high-half heap or stack slots.
    vm::k::init(plat.memory(), platform::devices());
    vm::enable(vm::k::pagetable());

    // Initialize the process table and the single kernel-lifetime system
    // process (PID 0) around the shared kernel root page table; every kernel
    // thread across all harts runs in this process.
    proc::init(vm::k::pagetable());

    LOG_DEBUG("boot: satp={:#018x}", riscv::csrr(satp));

    // Probe controllers before devices so device IRQ registration can use the
    // installed external-interrupt controller.
    drivers::probe_all(platform::devices());

    // Defer VFS setup and initial workload launch to a runnable kernel thread
    // so sleepable primitives (`Mutex` / `FsMutex`) always see a real,
    // interrupt-enabled thread context.
    (void)proc::kernel_proc()->spawn_kernel_thread(&kernel_init);

    // Start secondary harts via SBI HSM only after all shared kernel state has
    // been initialized and published.
    start_secondary_harts(plat, hartid, boot_stack_slots);

    sched::start_hart(&idle);
}

extern "C" [[noreturn]] void kmain_secondary(uint64_t hartid) {
    // Called after `_secondary_entry` set `tp = cpuid` (1..boot_stack_slots-1)
    // and `secondary_entry` initialized baseline S-mode CSRs. All shared kernel
    // state was already published before `sbi::hsm::hart_start()`.
    hart::init(hartid);
    trap::init_hart();

    enable_adue();
    vm::enable(vm::k::pagetable());

#if SEELE_TESTS
    (void)proc::kernel_proc()->spawn_kernel_thread(&ktest::worker_entry);
#endif

    sched::start_hart(&idle);
}
