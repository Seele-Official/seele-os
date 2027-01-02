#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <string.h>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "arch/sbi/table.h"
#include "arch/sbi/types.h"
#include "concurrency/intr_guard.h"
#include "diag/console.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/elf_format.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"
#include "test/ktest.h"
#include "test/rv_asm.h"
#include "test/test_wait.h"
#include "uapi/syscall.h"
#include "uapi/syscall_table.h"
#include "util/enum.h"
#include "util/format.h"
#include "util/unique_ptr.h"

namespace {

using namespace ktest::rv;

constexpr Vaddr SPIN_CODE_VA = vm::u::BASE + 0x10000;
constexpr Vaddr EXIT_CODE_VA = vm::u::BASE + 0x11000;

[[nodiscard]] constexpr Vaddr thread_stack_top(size_t index) noexcept {
    // Space each test thread's 1-page stack 2 pages apart (leaving an unmapped
    // guard page between stacks).
    return vm::u::STACK_TOP - index * 2 * riscv::PGSIZE;
}

// Map two U-mode code pages (`SPIN_CODE_VA` = infinite loop, `EXIT_CODE_VA` =
// `EXIT_GROUP(exit_code)`) and `stack_count` distinct 1-page user stacks.
[[nodiscard]] vm::UniquePageTable make_multithread_pagetable(int32_t exit_code,
                                                             size_t stack_count) noexcept {
    vm::UniquePageTable pt = vm::create_process_pagetable();
    phymem::UniquePage spin_pa = phymem::alloc();
    phymem::UniquePage exit_pa = phymem::alloc();
    if(!pt || !spin_pa || !exit_pa) {
        return {};
    }

    const uint32_t spin_prog[] = {
        rv_beq(X0, X0, 0),
    };
    const uint32_t exit_prog[] = {
        rv_addi(A0, X0, exit_code),
        rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::EXIT_GROUP)),
        RV_ECALL,
    };

    auto* const spin_dst = to_pointer<uint32_t>(vm::k::p2v(spin_pa.get()));
    auto* const exit_dst = to_pointer<uint32_t>(vm::k::p2v(exit_pa.get()));
    memset(spin_dst, 0, riscv::PGSIZE);
    memset(exit_dst, 0, riscv::PGSIZE);
    memcpy(spin_dst, spin_prog, sizeof(spin_prog));
    memcpy(exit_dst, exit_prog, sizeof(exit_prog));

    if(!vm::u::map(pt.get(), SPIN_CODE_VA, std::move(spin_pa), riscv::PTE_R | riscv::PTE_X) ||
       !vm::u::map(pt.get(), EXIT_CODE_VA, std::move(exit_pa), riscv::PTE_R | riscv::PTE_X)) {
        return {};
    }

    for(size_t i = 0; i < stack_count; ++i) {
        phymem::UniquePage stack_pa = phymem::alloc();
        if(!stack_pa) {
            return {};
        }
        memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);
        const Vaddr page_va = thread_stack_top(i) - riscv::PGSIZE;
        if(!vm::u::map(pt.get(), page_va, std::move(stack_pa), riscv::PTE_R | riscv::PTE_W)) {
            return {};
        }
    }

    riscv::fence_i();
    return pt;
}

consteval bool check_sbi_table_metadata() noexcept {
    size_t sbi_count = 0;
    size_t spec_version_arity = 99;
    size_t hart_start_arity = 0;
    size_t sfence_asid_arity = 0;
    size_t fwft_set_arity = 0;
    size_t fwft_get_arity = 0;

    template for(constexpr sbi::call_desc entry: sbi::SBI_TABLE) {
        constexpr auto eid = entry.eid;
        constexpr auto fid = entry.fid;
        constexpr auto name = entry.name();
        constexpr size_t arity = std::meta::parameters_of(entry.fn).size();
        ++sbi_count;
        if(sbi::call_name(eid, fid).value_or("") != name) {
            return false;
        }
        if constexpr(eid == sbi::eid::BASE && fid == 0) {
            spec_version_arity = arity;
        } else if constexpr(eid == sbi::eid::HSM && fid == 0) {
            hart_start_arity = arity;
        } else if constexpr(eid == sbi::eid::RFNC && fid == 2) {
            sfence_asid_arity = arity;
        } else if constexpr(eid == sbi::eid::FWFT && fid == 0) {
            fwft_set_arity = arity;
        } else if constexpr(eid == sbi::eid::FWFT && fid == 1) {
            fwft_get_arity = arity;
        }
    }

    return sbi_count == 22 && spec_version_arity == 0 && hart_start_arity == 3 &&
           sfence_asid_arity == 5 && fwft_set_arity == 3 && fwft_get_arity == 1 &&
           !sbi::call_name(sbi::eid::BASE, 7).has_value();
}

struct[[= ktest::suite{"proc"}]] ProcSuite {
    proc::Pid smp_pid = 0;
    size_t smp_baseline_user = 0;

    [[= ktest::test]] static void manager_pid_and_traversal() {
        const size_t baseline_total = proc::process_count();
        const size_t baseline_user = proc::user_process_count();

        // PID 0 is the kernel-lifetime system process.
        proc::Process* const kproc = proc::kernel_proc();
        KTEST_ASSERT_NE(kproc, nullptr);
        KTEST_EXPECT_EQ(kproc->pid(), proc::KERNEL_PID);
        KTEST_EXPECT(kproc->is_kernel());
        KTEST_EXPECT_GE(kproc->thread_count(), size_t{1});

        proc::ProcessHandle found_kernel = proc::find(proc::KERNEL_PID);
        KTEST_ASSERT(static_cast<bool>(found_kernel));
        KTEST_EXPECT_EQ(found_kernel.get(), kproc);
        found_kernel.reset();

        KTEST_EXPECT(!proc::find(999'999));

        proc::ProcessHandle p1 = proc::Process::create(make_multithread_pagetable(0, 1));
        proc::ProcessHandle p2 = proc::Process::create(make_multithread_pagetable(0, 1));
        const proc::Pid pid1 = p1->pid();
        const proc::Pid pid2 = p2->pid();

        KTEST_EXPECT(!p1->is_kernel());
        KTEST_EXPECT(!p2->is_kernel());
        KTEST_EXPECT_GE(pid1, proc::Pid{1});
        KTEST_EXPECT_EQ(pid2, pid1 + 1);
        KTEST_EXPECT_EQ(p1->state(), proc::ProcessState::Created);
        KTEST_EXPECT_EQ(p2->state(), proc::ProcessState::Created);
        KTEST_EXPECT(!proc::find(pid1));
        KTEST_EXPECT(!proc::find(pid2));
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);
        KTEST_EXPECT_EQ(proc::process_count(), baseline_total);

        (void)p1->start(SPIN_CODE_VA, thread_stack_top(0));
        (void)p2->start(SPIN_CODE_VA, thread_stack_top(0));
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user + 2);
        KTEST_EXPECT_EQ(proc::process_count(), baseline_total + 2);

        KTEST_EXPECT_EQ(proc::find(pid1).get(), p1.get());
        KTEST_EXPECT_EQ(proc::find(pid2).get(), p2.get());

        proc::ProcessHandle by_pred =
            proc::find_if([pid2](const proc::Process& p) noexcept { return p.pid() == pid2; });
        KTEST_EXPECT_EQ(by_pred.get(), p2.get());
        by_pred.reset();

        bool saw_kernel = false;
        bool saw_p1 = false;
        bool saw_p2 = false;
        size_t visited = 0;
        proc::for_each([&](const proc::Process& p) noexcept {
            ++visited;
            if(p.pid() == proc::KERNEL_PID) {
                saw_kernel = true;
            } else if(p.pid() == pid1) {
                saw_p1 = true;
            } else if(p.pid() == pid2) {
                saw_p2 = true;
            }
        });
        KTEST_EXPECT(saw_kernel);
        KTEST_EXPECT(saw_p1);
        KTEST_EXPECT(saw_p2);
        KTEST_EXPECT_GE(visited, baseline_total + 2);

        // Early stop via bool callback.
        size_t stopped_after = 0;
        proc::for_each([&](const proc::Process&) noexcept {
            ++stopped_after;
            return false;
        });
        KTEST_EXPECT_EQ(stopped_after, size_t{1});

        p1->terminate(0);
        (void)p1->wait();
        KTEST_EXPECT(!proc::find(pid1));
        KTEST_EXPECT_EQ(proc::find(pid2).get(), p2.get());
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user + 1);
        KTEST_EXPECT_EQ(proc::process_count(), baseline_total + 1);
        p1.reset();

        p2->terminate(0);
        (void)p2->wait();
        KTEST_EXPECT(!proc::find(pid2));
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);
        KTEST_EXPECT_EQ(proc::process_count(), baseline_total);
        p2.reset();
    }

    [[= ktest::test]] static void thread_query_and_terminate() {
        const size_t baseline_user = proc::user_process_count();

        // Part A: Process::terminate() on a zero-thread user process frees its
        // user address space immediately and transitions directly to Exited.
        {
            vm::UniquePageTable pt = make_multithread_pagetable(0, 1);
            KTEST_ASSERT(static_cast<bool>(pt));
            proc::ProcessHandle uproc = proc::Process::create(std::move(pt));
            KTEST_EXPECT_EQ(uproc->state(), proc::ProcessState::Created);
            KTEST_EXPECT(!proc::find(uproc->pid()));

            uproc->terminate(17);
            KTEST_EXPECT_EQ(uproc->state(), proc::ProcessState::Exited);
            KTEST_EXPECT_EQ(uproc->thread_count(), size_t{0});
            KTEST_EXPECT(is_null(uproc->pagetable()));
            KTEST_EXPECT_EQ(uproc->satp(), uint64_t{0});

            const std::optional<proc::exit_status> polled = uproc->try_status();
            KTEST_ASSERT_OK(polled);
            KTEST_EXPECT_EQ(polled->code, int64_t{17});
            KTEST_EXPECT_EQ(polled->fault_cause, uint64_t{0});

            const proc::exit_status waited = uproc->wait();
            KTEST_EXPECT_EQ(waited.code, int64_t{17});

            // Cannot spawn threads once terminated.
            KTEST_EXPECT(!uproc->spawn_user_thread(EXIT_CODE_VA, thread_stack_top(0)).has_value());
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);

        // Part B: Inspect active threads via with_thread() / for_each_thread() and
        // terminate them externally via Process::terminate().
        {
            vm::UniquePageTable pt = make_multithread_pagetable(0, 2);
            KTEST_ASSERT(static_cast<bool>(pt));
            proc::ProcessHandle uproc = proc::Process::create(std::move(pt));
            const proc::Pid pid = uproc->pid();

            Vaddr kstack1{};
            Vaddr kstack2{};
            {
                IntrGuard intr_guard{};
                const proc::Tid t1 = uproc->start(SPIN_CODE_VA, thread_stack_top(0));
                const std::optional<proc::Tid> t2 =
                    uproc->spawn_user_thread(SPIN_CODE_VA, thread_stack_top(1));
                KTEST_ASSERT_OK(t2);
                KTEST_EXPECT_NE(t1, *t2);
                KTEST_EXPECT_EQ(uproc->thread_count(), size_t{2});

                KTEST_ASSERT(uproc->with_thread(t1, [&](const proc::Thread& t) noexcept {
                    kstack1 = t.kstack().base();
                    KTEST_EXPECT_EQ(t.state(), proc::ThreadState::Ready);
                    KTEST_EXPECT(t.is_user());
                }));
                KTEST_ASSERT(uproc->with_thread(*t2, [&](const proc::Thread& t) noexcept {
                    kstack2 = t.kstack().base();
                    KTEST_EXPECT_EQ(t.state(), proc::ThreadState::Ready);
                }));
                KTEST_EXPECT(!uproc->with_thread(999'999, [](const proc::Thread&) noexcept {}));

                size_t seen = 0;
                bool saw_t1 = false;
                bool saw_t2 = false;
                uproc->for_each_thread([&](const proc::Thread& t) noexcept {
                    ++seen;
                    if(t.tid() == t1) {
                        saw_t1 = true;
                    } else if(t.tid() == *t2) {
                        saw_t2 = true;
                    }
                });
                KTEST_EXPECT_EQ(seen, size_t{2});
                KTEST_EXPECT(saw_t1);
                KTEST_EXPECT(saw_t2);

                size_t stopped_after = 0;
                uproc->for_each_thread([&](const proc::Thread&) noexcept {
                    ++stopped_after;
                    return false;
                });
                KTEST_EXPECT_EQ(stopped_after, size_t{1});
            }

            uproc->terminate(23);
            const proc::exit_status waited = uproc->wait();
            KTEST_EXPECT_EQ(waited.code, int64_t{23});
            KTEST_EXPECT_EQ(waited.fault_cause, uint64_t{0});
            KTEST_EXPECT_EQ(uproc->state(), proc::ProcessState::Exited);
            KTEST_EXPECT_EQ(uproc->thread_count(), size_t{0});
            KTEST_EXPECT(is_null(uproc->pagetable()));
            KTEST_EXPECT_EQ(uproc->satp(), uint64_t{0});
            KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);
            KTEST_EXPECT(!proc::find(pid));

            const vm::k::UniqueStack slot_a = vm::k::alloc_stack();
            const vm::k::UniqueStack slot_b = vm::k::alloc_stack();
            KTEST_ASSERT(static_cast<bool>(slot_a) && static_cast<bool>(slot_b));
            const bool same_pair = (slot_a.get() == kstack1 && slot_b.get() == kstack2) ||
                                   (slot_a.get() == kstack2 && slot_b.get() == kstack1);
            KTEST_EXPECT(same_pair);

            uproc.reset();
        }
    }

    [[= ktest::test]] static void multithread_cooperative_exit() {
        const size_t baseline_user = proc::user_process_count();

        vm::UniquePageTable pt = make_multithread_pagetable(42, 2);
        KTEST_ASSERT(static_cast<bool>(pt));
        proc::ProcessHandle uproc = proc::Process::create(std::move(pt));

        Vaddr kstack_spin{};
        Vaddr kstack_exit{};
        {
            IntrGuard intr_guard{};
            const proc::Tid t_spin = uproc->start(SPIN_CODE_VA, thread_stack_top(0));
            const std::optional<proc::Tid> t_exit =
                uproc->spawn_user_thread(EXIT_CODE_VA, thread_stack_top(1));
            KTEST_ASSERT_OK(t_exit);

            KTEST_ASSERT(uproc->with_thread(t_spin, [&](const proc::Thread& t) noexcept {
                kstack_spin = t.kstack().base();
            }));
            KTEST_ASSERT(uproc->with_thread(*t_exit, [&](const proc::Thread& t) noexcept {
                kstack_exit = t.kstack().base();
            }));
        }

        // t_exit calls EXIT_GROUP(42), setting ProcessState::Exiting; t_spin
        // observes process().is_exiting() on its next trap boundary and exits.
        const proc::exit_status status = uproc->wait();
        KTEST_EXPECT_EQ(status.code, int64_t{42});
        KTEST_EXPECT_EQ(status.fault_cause, uint64_t{0});
        KTEST_EXPECT_EQ(uproc->thread_count(), size_t{0});
        KTEST_EXPECT(is_null(uproc->pagetable()));
        KTEST_EXPECT_EQ(uproc->satp(), uint64_t{0});

        const vm::k::UniqueStack slot_a = vm::k::alloc_stack();
        const vm::k::UniqueStack slot_b = vm::k::alloc_stack();
        KTEST_ASSERT(static_cast<bool>(slot_a) && static_cast<bool>(slot_b));
        const bool same_pair = (slot_a.get() == kstack_spin && slot_b.get() == kstack_exit) ||
                               (slot_a.get() == kstack_exit && slot_b.get() == kstack_spin);
        KTEST_EXPECT(same_pair);

        uproc.reset();
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);
    }

    [[= ktest::smp]] void smp_multithread_process_exit() {
        const size_t harts = ktest::hart_count();
        const uint64_t self = cpuid();

        proc::ProcessHandle local_owner{};

        if(self == 0) {
            this->smp_baseline_user = proc::user_process_count();
            vm::UniquePageTable pt = make_multithread_pagetable(55, harts + 1);
            KTEST_ASSERT(static_cast<bool>(pt));
            local_owner = proc::Process::create(std::move(pt));
            this->smp_pid = local_owner->pid();
            (void)local_owner->start(SPIN_CODE_VA, thread_stack_top(0));
        }
        KTEST_BARRIER();

        // Every secondary hart looks up the shared user process via proc::find(),
        // traverses the table concurrently, and spawns a spinning U-mode thread on
        // its own hart.
        if(self > 0) {
            proc::ProcessHandle found = proc::find(this->smp_pid);
            KTEST_ASSERT(static_cast<bool>(found));

            bool saw_target = false;
            proc::for_each([&](const proc::Process& p) noexcept {
                if(p.pid() == this->smp_pid) {
                    saw_target = true;
                }
            });
            KTEST_EXPECT(saw_target);

            const std::optional<proc::Tid> tid =
                found->spawn_user_thread(SPIN_CODE_VA, thread_stack_top(self));
            KTEST_ASSERT_OK(tid);
        }
        KTEST_BARRIER();

        if(self == 0) {
            KTEST_EXPECT_GE(local_owner->thread_count(), harts);
            // Spawn the exiting thread that calls EXIT_GROUP(55).
            const std::optional<proc::Tid> exiter =
                local_owner->spawn_user_thread(EXIT_CODE_VA, thread_stack_top(harts));
            KTEST_ASSERT_OK(exiter);

            const proc::exit_status status = local_owner->wait();
            KTEST_EXPECT_EQ(status.code, int64_t{55});
            KTEST_EXPECT_EQ(status.fault_cause, uint64_t{0});
            KTEST_EXPECT_EQ(local_owner->thread_count(), size_t{0});
            KTEST_EXPECT(is_null(local_owner->pagetable()));
            KTEST_EXPECT_EQ(local_owner->satp(), uint64_t{0});
        }
        KTEST_BARRIER();

        if(self == 0) {
            local_owner.reset();

            // On SMP, the last thread may finish destroying itself and releasing
            // its ProcessHandle on another hart right after wait() unblocked.
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::user_process_count() == this->smp_baseline_user; }));
            KTEST_EXPECT(!proc::find(this->smp_pid));
        }
        KTEST_BARRIER();
    }

    [[= ktest::test]] static void reflection_metadata() {
        // Empty strong-typedef enums stay safe and return nullopt/fallback.
        static_assert(enum_name(paddr(0)) == std::nullopt);
        static_assert(enum_name(Vaddr{}, "none") == "none");
        static_assert(enum_cast<Paddr>(0ull) == std::nullopt);

        // Compile-time verification of reflected SBI metadata.
        static_assert(sbi::SBI_CALL_COUNT == 22);
        static_assert(sbi::SBI_TABLE.size() == 22);
        static_assert(sbi::call_name(sbi::eid::BASE, 0) ==
                      std::string_view{"sbi_get_spec_version"});
        static_assert(sbi::call_name(sbi::eid::BASE, 6) == std::string_view{"sbi_get_mimpid"});
        static_assert(sbi::call_name(sbi::eid::TIME, 0) == std::string_view{"sbi_set_timer"});
        static_assert(sbi::call_name(sbi::eid::IPI, 0) == std::string_view{"sbi_send_ipi"});
        static_assert(sbi::call_name(sbi::eid::RFNC, 0) == std::string_view{"sbi_remote_fence_i"});
        static_assert(sbi::call_name(sbi::eid::RFNC, 2) ==
                      std::string_view{"sbi_remote_sfence_vma_asid"});
        static_assert(sbi::call_name(sbi::eid::HSM, 0) == std::string_view{"sbi_hart_start"});
        static_assert(sbi::call_name(sbi::eid::HSM, 3) == std::string_view{"sbi_hart_suspend"});
        static_assert(sbi::call_name(sbi::eid::SRST, 0) == std::string_view{"sbi_system_reset"});
        static_assert(sbi::call_name(sbi::eid::DBCN, 2) ==
                      std::string_view{"sbi_debug_console_write_byte"});
        static_assert(sbi::call_name(sbi::eid::FWFT, 0) == std::string_view{"sbi_fwft_set"});
        static_assert(sbi::call_name(sbi::eid::FWFT, 1) == std::string_view{"sbi_fwft_get"});
        static_assert(sbi::call_name(sbi::eid::FWFT, 99) == std::nullopt);
        static_assert(sbi::call_name(0xdeadbeefull, 0) == std::nullopt);

        static_assert(formattable<sbi::Error>);
        static_assert(BitmaskEnum<sbi::FwftFlags>);
        static_assert(formattable<console::Level>);
        static_assert(formattable<elf::Error>);

        KTEST_EXPECT_EQ(enum_name(proc::ThreadState::Created, "unknown"), "created");
        KTEST_EXPECT_EQ(enum_name(proc::ThreadState::BlockingKillable, "unknown"),
                        "blocking(killable)");
        KTEST_EXPECT_EQ(enum_name(proc::ThreadState::BlockedInterruptible, "unknown"),
                        "blocked(interruptible)");
        KTEST_EXPECT_EQ(enum_name(static_cast<proc::ThreadState>(999u), "unknown"), "unknown");

        KTEST_EXPECT_EQ(uapi::SYSCALL_COUNT, size_t{31});
        KTEST_EXPECT_EQ(uapi::syscall_name(uapi::sys::READ).value_or(""), "sys_read");
        KTEST_EXPECT_EQ(uapi::syscall_name(uapi::sys::CLOSE).value_or(""), "sys_close");
        KTEST_EXPECT_EQ(uapi::syscall_name(uapi::sys::OPEN).value_or(""), "sys_open");
        KTEST_EXPECT_EQ(uapi::syscall_name(uapi::sys::DUP2).value_or(""), "sys_dup2");
        KTEST_EXPECT_EQ(uapi::syscall_name(uapi::sys::GETCWD).value_or(""), "sys_getcwd");
        KTEST_EXPECT_EQ(uapi::syscall_name(uapi::sys::SPAWN).value_or(""), "sys_spawn");
        KTEST_EXPECT(!uapi::syscall_name(999999).has_value());

        // Project enum labels.
        KTEST_EXPECT_EQ(enum_name(console::Level::Debug), "[DEBUG] ");
        KTEST_EXPECT_EQ(enum_name(console::Level::Info), "[INFO] ");
        KTEST_EXPECT_EQ(enum_name(console::Level::Warn), "[WARN] ");
        KTEST_EXPECT_EQ(enum_name(console::Level::Err), "[ERROR] ");

        KTEST_EXPECT_EQ(elf::error_name(elf::Error::Ok), "ok");
        KTEST_EXPECT_EQ(elf::error_name(elf::Error::BadMagic), "invalid ELF magic");
        KTEST_EXPECT_EQ(elf::error_name(elf::Error::BadSegmentFlags),
                        "invalid or non-W^X segment permissions");
        KTEST_EXPECT_EQ(elf::error_name(static_cast<elf::Error>(255)), "unknown");

        // Project enum formatting.
        char fmt_buf[128]{};
        const size_t fmt_n = format_to(std::span<char>{fmt_buf},
                                       "{}|{}|{}|{}|{:<8}|{}",
                                       console::Level::Warn,
                                       static_cast<console::Level>(99),
                                       elf::Error::BadMagic,
                                       static_cast<elf::Error>(99),
                                       uapi::ProcState::Alive,
                                       static_cast<uapi::ProcState>(99));
        KTEST_EXPECT_EQ(std::string_view(fmt_buf, fmt_n),
                        "[WARN] |[UNKNOWN] |invalid ELF magic|unknown|alive   |unknown");

        // Reflected SBI table metadata (evaluated at compile time to avoid GCC 16
        // early_uninit ICE when combining `template for` with UBSan at -O0).
        static_assert(check_sbi_table_metadata());

        KTEST_EXPECT_EQ(enum_name(sbi::Error::Success), "SBI_SUCCESS");
        KTEST_EXPECT_EQ(enum_name(sbi::Error::NotSupported), "SBI_ERR_NOT_SUPPORTED");
        KTEST_EXPECT_EQ(enum_name(sbi::Error::DeniedLocked), "SBI_ERR_DENIED_LOCKED");

        KTEST_EXPECT(has_flag(sbi::FwftFlags::Lock, sbi::FwftFlags::Lock));
        KTEST_EXPECT(!has_flag(sbi::FwftFlags::None, sbi::FwftFlags::Lock));
    }

    [[= ktest::test]] static void vfs_context_inheritance_and_cleanup() {
        const size_t baseline_user = proc::user_process_count();

        // PID 0 has no VFS namespace or cwd.
        KTEST_EXPECT(!proc::kernel_proc()->ns());
        KTEST_EXPECT(!proc::kernel_proc()->cwd());

        RefPtr<fs::Namespace> root_ns = fs::root_namespace();
        KTEST_ASSERT(static_cast<bool>(root_ns));
        KTEST_ASSERT_OK(root_ns->mkdir("/proc_vfs_test"));
        auto sub_chan = root_ns->walk("/proc_vfs_test");
        KTEST_ASSERT_OK(sub_chan);

        // 1. Default VFS inheritance & 0-thread terminate() synchronous cleanup.
        {
            proc::ProcessHandle p_def =
                proc::Process::create(vm::create_process_pagetable(), "vfs_def");
            KTEST_ASSERT(static_cast<bool>(p_def->ns()));
            KTEST_ASSERT(static_cast<bool>(p_def->cwd()));
            KTEST_EXPECT_EQ(p_def->ns().get(), root_ns.get());
            KTEST_EXPECT_EQ(p_def->cwd()->path(), std::string_view{"/"});

            p_def->set_cwd(*sub_chan);
            KTEST_EXPECT_EQ(p_def->cwd()->path(), std::string_view{"/proc_vfs_test"});

            RefPtr<fs::Namespace> alt_ns = root_ns->clone();
            const proc::vfs_context root_ctx = proc::root_vfs();
            KTEST_EXPECT_EQ(root_ctx.ns.get(), root_ns.get());
            KTEST_EXPECT_EQ(root_ctx.cwd->path(), std::string_view{"/"});
            const proc::vfs_context alt_ctx = proc::make_vfs(alt_ns);
            KTEST_EXPECT_EQ(alt_ctx.ns.get(), alt_ns.get());
            KTEST_EXPECT_EQ(alt_ctx.cwd->path(), std::string_view{"/"});

            p_def->set_vfs(proc::vfs_context{alt_ns, *sub_chan});
            KTEST_EXPECT_EQ(p_def->ns().get(), alt_ns.get());
            KTEST_EXPECT_EQ(p_def->cwd()->path(), std::string_view{"/proc_vfs_test"});
            p_def->set_vfs(proc::vfs_context{root_ns, *sub_chan});
            KTEST_EXPECT_EQ(p_def->ns().get(), root_ns.get());

            auto ephem = root_ns->create("/proc_vfs_test/ephem0",
                                         fs::OpenMode::ReadWrite | fs::OpenMode::RemoveOnClose,
                                         fs::Mode::DefaultFile);
            KTEST_ASSERT_OK(ephem);
            KTEST_ASSERT_OK(p_def->fds().insert(std::move(*ephem)));
            KTEST_EXPECT_OK(root_ns->stat("/proc_vfs_test/ephem0"));

            p_def->terminate(0);
            KTEST_EXPECT_EQ(p_def->fds().count(), size_t{0});
            KTEST_EXPECT(!p_def->ns());
            KTEST_EXPECT(!p_def->cwd());
            KTEST_EXPECT_ERR(root_ns->stat("/proc_vfs_test/ephem0"), uapi::err::NOENT);

            // set_cwd() and set_vfs() after Exited must remain no-ops.
            p_def->set_cwd(*sub_chan);
            KTEST_EXPECT(!p_def->cwd());
            p_def->set_vfs(proc::vfs_context{alt_ns, *sub_chan});
            KTEST_EXPECT(!p_def->ns());
            KTEST_EXPECT(!p_def->cwd());
        }

        // 1b. Dropping an unstarted Created ProcessHandle without start() or
        //     terminate() reclaims its address space, fds, and VFS refs automatically.
        {
            proc::ProcessHandle p_drop =
                proc::Process::create(vm::create_process_pagetable(), "vfs_drop");
            KTEST_EXPECT_EQ(p_drop->state(), proc::ProcessState::Created);
            auto ephem = root_ns->create("/proc_vfs_test/ephem_drop",
                                         fs::OpenMode::ReadWrite | fs::OpenMode::RemoveOnClose,
                                         fs::Mode::DefaultFile);
            KTEST_ASSERT_OK(ephem);
            KTEST_ASSERT_OK(p_drop->fds().insert(std::move(*ephem)));
            KTEST_EXPECT_OK(root_ns->stat("/proc_vfs_test/ephem_drop"));
        }
        KTEST_EXPECT_ERR(root_ns->stat("/proc_vfs_test/ephem_drop"), uapi::err::NOENT);
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);

        // 2. Explicit pre-built FdTable + ns/cwd inheritance & last-thread
        //    retirement synchronous cleanup.
        {
            RefPtr<fs::Namespace> cloned_ns = root_ns->clone();
            vm::UniquePageTable pt = make_multithread_pagetable(11, 1);
            KTEST_ASSERT(static_cast<bool>(pt));

            auto ephem = cloned_ns->create("/proc_vfs_test/ephem1",
                                           fs::OpenMode::ReadWrite | fs::OpenMode::RemoveOnClose,
                                           fs::Mode::DefaultFile);
            KTEST_ASSERT_OK(ephem);
            UniquePtr<proc::FdTable> child_fds = make_unique<proc::FdTable>();
            KTEST_ASSERT_OK(child_fds->insert(std::move(*ephem)));
            KTEST_EXPECT_OK(root_ns->stat("/proc_vfs_test/ephem1"));

            proc::ProcessHandle child =
                proc::Process::create(std::move(pt),
                                      "vfs_inh",
                                      std::move(child_fds),
                                      proc::vfs_context{cloned_ns, *sub_chan});
            KTEST_EXPECT_EQ(child->ns().get(), cloned_ns.get());
            KTEST_ASSERT(static_cast<bool>(child->cwd()));
            KTEST_EXPECT_EQ(child->cwd()->path(), std::string_view{"/proc_vfs_test"});
            KTEST_EXPECT_EQ(child->fds().count(), size_t{1});

            (void)child->start(EXIT_CODE_VA, thread_stack_top(0));

            const proc::exit_status st = child->wait();
            KTEST_EXPECT_EQ(st.code, int64_t{11});
            KTEST_EXPECT_EQ(child->fds().count(), size_t{0});
            KTEST_EXPECT(!child->ns());
            KTEST_EXPECT(!child->cwd());
            KTEST_EXPECT_ERR(root_ns->stat("/proc_vfs_test/ephem1"), uapi::err::NOENT);
        }

        KTEST_ASSERT_OK(root_ns->remove("/proc_vfs_test"));
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_user);
    }
};

static_assert(sizeof(ProcSuite) <= 2048);
KTEST_SUITE(ProcSuite);

}  // namespace
