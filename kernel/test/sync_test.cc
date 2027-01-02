#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "concurrency/intr_guard.h"
#include "concurrency/latch.h"
#include "concurrency/mutex.h"
#include "concurrency/semaphore.h"
#include "concurrency/spinlock.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "proc/thread.h"
#include "sched/schedule.h"
#include "sched/sleep_mode.h"
#include "test/ktest.h"
#include "test/test_wait.h"
#include "util/lock_guard.h"

namespace {

void yield_rounds(size_t rounds) noexcept {
    for(size_t i = 0; i < rounds; ++i) {
        IntrGuard intr_guard{};
        sched::yield();
    }
}

enum class SyncKind : uint8_t { MutexWait, SemWait, LatchWait, LatchArrive };

struct helper_wait_ctx {
    SyncKind kind = SyncKind::MutexWait;
    sched::SleepMode mode = sched::SleepMode::Uninterruptible;
    Mutex* mtx = nullptr;
    Semaphore* sem = nullptr;
    Latch* latch = nullptr;
    Latch* started = nullptr;
    Latch* done = nullptr;
    std::atomic<bool> acquired{false};
    std::atomic<bool> returned{false};
    std::atomic<uint64_t>* cs_counter = nullptr;
};

helper_wait_ctx* g_helper_slot_a = nullptr;
helper_wait_ctx* g_helper_slot_b = nullptr;

void run_helper_ctx(helper_wait_ctx* ctx) noexcept {
    ctx->started->count_down();
    bool ok = false;
    switch(ctx->kind) {
        case SyncKind::MutexWait:
            switch(ctx->mode) {
                case sched::SleepMode::Uninterruptible:
                    ctx->mtx->lock();
                    ok = true;
                    break;
                case sched::SleepMode::Killable: ok = ctx->mtx->lock_killable(); break;
                case sched::SleepMode::Interruptible: ok = ctx->mtx->lock_interruptible(); break;
            }
            if(ok) {
                if(ctx->cs_counter != nullptr) {
                    ctx->cs_counter->fetch_add(1, std::memory_order_acq_rel);
                }
                ctx->mtx->unlock();
            }
            break;
        case SyncKind::SemWait:
            switch(ctx->mode) {
                case sched::SleepMode::Uninterruptible:
                    ctx->sem->acquire();
                    ok = true;
                    break;
                case sched::SleepMode::Killable: ok = ctx->sem->acquire_killable(); break;
                case sched::SleepMode::Interruptible: ok = ctx->sem->acquire_interruptible(); break;
            }
            if(ok && ctx->cs_counter != nullptr) {
                ctx->cs_counter->fetch_add(1, std::memory_order_acq_rel);
            }
            break;
        case SyncKind::LatchWait:
            switch(ctx->mode) {
                case sched::SleepMode::Uninterruptible:
                    ctx->latch->wait();
                    ok = true;
                    break;
                case sched::SleepMode::Killable: ok = ctx->latch->wait_killable(); break;
                case sched::SleepMode::Interruptible: ok = ctx->latch->wait_interruptible(); break;
            }
            break;
        case SyncKind::LatchArrive:
            switch(ctx->mode) {
                case sched::SleepMode::Uninterruptible:
                    ctx->latch->arrive_and_wait();
                    ok = true;
                    break;
                case sched::SleepMode::Killable: ok = ctx->latch->arrive_and_wait_killable(); break;
                case sched::SleepMode::Interruptible:
                    ok = ctx->latch->arrive_and_wait_interruptible();
                    break;
            }
            break;
    }

    ctx->acquired.store(ok, std::memory_order_release);
    ctx->returned.store(true, std::memory_order_release);
    ctx->done->count_down();
}

void helper_entry_a() noexcept {
    riscv::intr_on();
    run_helper_ctx(g_helper_slot_a);
}

void helper_entry_b() noexcept {
    riscv::intr_on();
    run_helper_ctx(g_helper_slot_b);
}

[[nodiscard]] proc::ThreadState expected_blocked_state(sched::SleepMode mode) noexcept {
    return proc::to_blocked_state(proc::to_blocking_state(mode));
}

static_assert(std::constructible_from<LockGuard<Spinlock>, Spinlock&>);
static_assert(!std::constructible_from<LockGuard<Spinlock>, Spinlock&, killable_lock_t>);
static_assert(!std::constructible_from<LockGuard<Spinlock>, Spinlock&, interruptible_lock_t>);
static_assert(std::constructible_from<LockGuard<Mutex>, Mutex&>);
static_assert(std::constructible_from<LockGuard<Mutex>, Mutex&, try_lock_t>);
static_assert(std::constructible_from<LockGuard<Mutex>, Mutex&, killable_lock_t>);
static_assert(std::constructible_from<LockGuard<Mutex>, Mutex&, interruptible_lock_t>);

struct[[= ktest::suite{"sync"}]] SyncSuite {
    SyncSuite() noexcept = default;

    // Shared SMP fixture state (allocated once per SMP case on hart 0's shared
    // root-508 kernel stack and torn down automatically when all harts finish).
    Mutex smp_mutex{};
    std::atomic<bool> smp_mutex_in_cs{false};
    std::atomic<size_t> smp_mutex_waiters_ready{0};
    uint64_t smp_mutex_counter = 0;

    Spinlock smp_lock{};
    uint64_t smp_counter = 0;

    Semaphore ping{0};
    Semaphore pong{0};
    uint64_t handoff_seq = 0;

    Latch smp_broadcast_latch{1};
    std::optional<Latch> smp_arrive_latch{};
    std::atomic<uint64_t> smp_latch_payload{0};
    std::atomic<size_t> smp_latch_waiters_ready{0};

    std::atomic<proc::Thread*> smp_stress_waiter{nullptr};
    Latch* smp_stress_latch = nullptr;
    Semaphore* smp_stress_sem = nullptr;

    [[= ktest::test]] static void spinlock_irq_nesting() {
        Spinlock outer{};
        Spinlock inner{};

        KTEST_ASSERT(riscv::is_intr_on());
        KTEST_ASSERT_EQ(Spinlock::held_depth(), uint32_t{0});

        {
            LockGuard g1{outer};
            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{1});

            {
                LockGuard g2{inner};
                KTEST_EXPECT(!riscv::is_intr_on());
                KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{2});
            }

            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{1});
        }

        KTEST_EXPECT(riscv::is_intr_on());
        KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});

        // Acquiring a lock while interrupts are already masked keeps them masked
        // on unlock.
        {
            IntrGuard intr_guard{};
            {
                LockGuard g{outer};
                KTEST_EXPECT(!riscv::is_intr_on());
                KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{1});
            }
            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
        }
        KTEST_EXPECT(riscv::is_intr_on());
    }

    [[= ktest::test]] static void intr_guard_nesting() {
        Spinlock lock{};

        KTEST_ASSERT(riscv::is_intr_on());
        KTEST_ASSERT_EQ(Spinlock::held_depth(), uint32_t{0});

        // Nested IntrGuards keep interrupts disabled until the outermost exits,
        // without touching spinlock interrupt_depth.
        {
            IntrGuard outer{};
            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});

            {
                IntrGuard inner{};
                KTEST_EXPECT(!riscv::is_intr_on());
                KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
            }

            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});

            // Yielding while masked by IntrGuard is legal because no spinlock is
            // held, and SIE remains clear on return.
            sched::yield();
            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
        }
        KTEST_EXPECT(riscv::is_intr_on());

        // Nesting IntrGuard inside Spinlock leaves interrupts masked until the
        // Spinlock unlocks.
        {
            LockGuard lock_guard{lock};
            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{1});
            {
                IntrGuard inner{};
                KTEST_EXPECT(!riscv::is_intr_on());
                KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{1});
            }
            KTEST_EXPECT(!riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{1});
        }
        KTEST_EXPECT(riscv::is_intr_on());
        KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
    }

    [[= ktest::test]] static void semaphore_nonblocking() {
        Semaphore sem{2};
        KTEST_EXPECT(sem.try_acquire());
        KTEST_EXPECT(sem.try_acquire());
        KTEST_EXPECT(!sem.try_acquire());

        sem.release();
        sem.acquire();
        KTEST_EXPECT(!sem.try_acquire());
    }

    [[= ktest::test]] static void mutex_basic() {
        Mutex mtx{};
        KTEST_ASSERT(riscv::is_intr_on());
        KTEST_ASSERT_EQ(Spinlock::held_depth(), uint32_t{0});

        KTEST_EXPECT(mtx.try_lock());
        KTEST_EXPECT(riscv::is_intr_on());
        KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
        KTEST_EXPECT(!mtx.try_lock());
        mtx.unlock();

        {
            LockGuard guard{mtx};
            KTEST_EXPECT(riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
            KTEST_EXPECT(!mtx.try_lock());
        }

        KTEST_EXPECT(mtx.try_lock());
        mtx.unlock();
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_mutex_contention() {
        constexpr uint64_t ROUNDS_PER_HART = 3;
        const size_t harts = ktest::hart_count();

        if(cpuid() == 0) {
            this->smp_mutex.lock();
        }
        KTEST_BARRIER();

        // Phase 1: force secondary harts to observe the held mutex, queue on
        // WaitQueue, and receive ownership via direct FIFO handoff.
        if(cpuid() == 0) {
            while(this->smp_mutex_waiters_ready.load(std::memory_order_acquire) < harts - 1) {
                if(ktest::current().aborted()) {
                    this->smp_mutex.unlock();
                    return;
                }
            }
            const uint64_t release_at = riscv::csrr(riscv::registers::time) + 1000;
            while(riscv::csrr(riscv::registers::time) < release_at) {}

            KTEST_EXPECT(!this->smp_mutex_in_cs.exchange(true, std::memory_order_acq_rel));
            ++this->smp_mutex_counter;
            this->smp_mutex_in_cs.store(false, std::memory_order_release);
            this->smp_mutex.unlock();
        } else {
            KTEST_EXPECT(!this->smp_mutex.try_lock());
            this->smp_mutex_waiters_ready.fetch_add(1, std::memory_order_release);

            LockGuard guard{this->smp_mutex};
            KTEST_EXPECT(riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
            KTEST_EXPECT(!this->smp_mutex_in_cs.exchange(true, std::memory_order_acq_rel));
            ++this->smp_mutex_counter;
            this->smp_mutex_in_cs.store(false, std::memory_order_release);
        }

        KTEST_BARRIER();

        // Phase 2: repeated multi-hart contention via LockGuard<Mutex>.
        for(uint64_t r = 0; r < ROUNDS_PER_HART; ++r) {
            LockGuard guard{this->smp_mutex};
            KTEST_EXPECT(riscv::is_intr_on());
            KTEST_EXPECT(!this->smp_mutex_in_cs.exchange(true, std::memory_order_acq_rel));
            ++this->smp_mutex_counter;
            const uint64_t spin_until = riscv::csrr(riscv::registers::time) + 200;
            while(riscv::csrr(riscv::registers::time) < spin_until) {}
            this->smp_mutex_in_cs.store(false, std::memory_order_release);
        }

        KTEST_BARRIER();
        if(cpuid() == 0) {
            KTEST_EXPECT_EQ(this->smp_mutex_counter, (1 + ROUNDS_PER_HART) * harts);
        }
    }

    [[= ktest::smp]] void smp_spinlock_counter() {
        constexpr uint64_t ROUNDS_PER_HART = 2000;

        KTEST_BARRIER();

        for(uint64_t i = 0; i < ROUNDS_PER_HART; ++i) {
            LockGuard guard{this->smp_lock};
            ++this->smp_counter;
        }

        KTEST_BARRIER();
        if(cpuid() == 0) {
            KTEST_EXPECT_EQ(this->smp_counter, ROUNDS_PER_HART * ktest::hart_count());
        }
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_semaphore_handoff() {
        // Stack-allocated WaitQueue::waiter nodes live in the shared root-508
        // kernel-stack window, so cross-hart Semaphore handoff unlinks them
        // directly. Keep round count small because wake() without IPI resumes an
        // idle remote hart on its next timer interrupt.
        constexpr uint64_t ROUNDS = 2;

        KTEST_BARRIER();

        if(cpuid() == 0) {
            for(uint64_t r = 0; r < ROUNDS; ++r) {
                ++this->handoff_seq;
                this->ping.release();
                this->pong.acquire();
                KTEST_EXPECT_EQ(this->handoff_seq, (r + 1) * 2);
            }
        } else if(cpuid() == 1) {
            for(uint64_t r = 0; r < ROUNDS; ++r) {
                this->ping.acquire();
                KTEST_EXPECT_EQ(this->handoff_seq, r * 2 + 1);
                ++this->handoff_seq;
                this->pong.release();
            }
        }

        KTEST_BARRIER();
    }

    [[= ktest::test]] static void latch_basic() {
        Latch zero{0};
        KTEST_EXPECT(zero.try_wait());
        zero.wait();
        zero.arrive_and_wait(0);
        KTEST_EXPECT(riscv::is_intr_on());
        KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});

        Latch counter{3};
        KTEST_EXPECT(!counter.try_wait());
        counter.count_down();
        KTEST_EXPECT(!counter.try_wait());
        counter.count_down(0);
        KTEST_EXPECT(!counter.try_wait());
        counter.count_down(2);
        KTEST_EXPECT(counter.try_wait());
        // Repeated wait() calls return immediately once the latch has opened.
        counter.wait();
        counter.wait();
        KTEST_EXPECT(riscv::is_intr_on());
        KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_latch_broadcast_and_arrive() {
        const size_t harts = ktest::hart_count();

        if(cpuid() == 0) {
            this->smp_arrive_latch.emplace(harts);
        }
        KTEST_BARRIER();

        // Phase 1: one-shot broadcast wake from hart 0 to all secondary harts.
        if(cpuid() == 0) {
            while(this->smp_latch_waiters_ready.load(std::memory_order_acquire) < harts - 1) {
                if(ktest::current().aborted()) {
                    this->smp_broadcast_latch.count_down();
                    return;
                }
            }
            const uint64_t release_at = riscv::csrr(riscv::registers::time) + 1000;
            while(riscv::csrr(riscv::registers::time) < release_at) {}

            this->smp_latch_payload.store(0x1a7c'0001ull, std::memory_order_relaxed);
            this->smp_broadcast_latch.count_down();
        } else {
            KTEST_EXPECT(!this->smp_broadcast_latch.try_wait());
            this->smp_latch_waiters_ready.fetch_add(1, std::memory_order_release);

            this->smp_broadcast_latch.wait();
            KTEST_EXPECT(this->smp_broadcast_latch.try_wait());
            KTEST_EXPECT_EQ(this->smp_latch_payload.load(std::memory_order_relaxed),
                            0x1a7c'0001ull);
            KTEST_EXPECT(riscv::is_intr_on());
            KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});
        }

        // Phase 2: all harts synchronize via arrive_and_wait().
        this->smp_arrive_latch->arrive_and_wait();
        KTEST_EXPECT(this->smp_arrive_latch->try_wait());
        KTEST_EXPECT(riscv::is_intr_on());
        KTEST_EXPECT_EQ(Spinlock::held_depth(), uint32_t{0});

        KTEST_BARRIER();
    }

    [[= ktest::test]] static void interrupt_modes_and_lock_guard() {
        const size_t kthreads_before = proc::kernel_proc()->thread_count();
        proc::Thread* const self = sched::current();
        KTEST_ASSERT_NE(self, nullptr);

        // 1. Tag-dispatched LockGuard acquisition and RAII release.
        {
            Mutex mtx{};
            {
                LockGuard guard{mtx, TRY_LOCK};
                KTEST_EXPECT(guard.owns_lock());
                KTEST_EXPECT(static_cast<bool>(guard));
                KTEST_EXPECT(!mtx.try_lock());
            }
            {
                LockGuard guard{mtx, KILLABLE_LOCK};
                KTEST_EXPECT(guard.owns_lock());
                KTEST_EXPECT(!mtx.try_lock());
            }
            {
                LockGuard guard{mtx, INTERRUPTIBLE_LOCK};
                KTEST_EXPECT(guard.owns_lock());
                guard.unlock();
                KTEST_EXPECT(!guard.owns_lock());
                KTEST_EXPECT(mtx.try_lock());
                mtx.unlock();
            }
        }

        // 2. Pre-armed pending interrupt fast paths on contended primitives.
        {
            Mutex mtx{};
            Latch held{1};
            Latch release_mtx{1};
            Latch holder_done{1};
            Semaphore sem{0};
            Latch latch{1};

            struct holder_ctx {
                Mutex* mtx;
                Latch* held;
                Latch* release;
                Latch* done;
            } hctx{&mtx, &held, &release_mtx, &holder_done};

            static holder_ctx* s_holder_ctx = nullptr;
            s_holder_ctx = &hctx;

            proc::Thread* const holder = proc::kernel_proc()->create_kernel_thread([]() noexcept {
                riscv::intr_on();
                s_holder_ctx->mtx->lock();
                s_holder_ctx->held->count_down();
                s_holder_ctx->release->wait();
                s_holder_ctx->mtx->unlock();
                s_holder_ctx->done->count_down();
            });
            sched::enqueue(holder);
            held.wait();

            // Contended TRY_LOCK fails without blocking.
            {
                LockGuard guard{mtx, TRY_LOCK};
                KTEST_EXPECT(!guard.owns_lock());
            }

            // Signal interrupts Interruptible but NOT Killable.
            self->set_interrupt_flag(proc::INTERRUPT_SIGNAL);
            KTEST_EXPECT(!mtx.lock_interruptible());
            {
                LockGuard guard{mtx, INTERRUPTIBLE_LOCK};
                KTEST_EXPECT(!guard.owns_lock());
            }
            KTEST_EXPECT(!sem.acquire_interruptible());
            KTEST_EXPECT(!latch.wait_interruptible());

            Latch arrive_sig{2};
            KTEST_EXPECT(!arrive_sig.arrive_and_wait_interruptible());
            KTEST_EXPECT(!arrive_sig.try_wait());
            arrive_sig.count_down();
            KTEST_EXPECT(arrive_sig.try_wait());

            self->clear_interrupt_flags(proc::INTERRUPT_SIGNAL);

            // Kill interrupts both Killable and Interruptible.
            self->set_interrupt_flag(proc::INTERRUPT_KILL);
            KTEST_EXPECT(!mtx.lock_killable());
            {
                LockGuard guard{mtx, KILLABLE_LOCK};
                KTEST_EXPECT(!guard.owns_lock());
            }
            KTEST_EXPECT(!mtx.lock_interruptible());
            KTEST_EXPECT(!sem.acquire_killable());
            KTEST_EXPECT(!sem.acquire_interruptible());
            KTEST_EXPECT(!latch.wait_killable());
            KTEST_EXPECT(!latch.wait_interruptible());

            Latch arrive_kill{2};
            KTEST_EXPECT(!arrive_kill.arrive_and_wait_killable());
            KTEST_EXPECT(!arrive_kill.try_wait());
            arrive_kill.count_down();
            KTEST_EXPECT(arrive_kill.try_wait());

            self->clear_interrupt_flags(proc::INTERRUPT_SIGNAL | proc::INTERRUPT_KILL);
            release_mtx.count_down();
            holder_done.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));
            s_holder_ctx = nullptr;
        }

        // 3. Blocked state discrimination across Mutex, Semaphore, and Latch.
        auto run_blocked_case = [&](SyncKind kind, sched::SleepMode mode) {
            Mutex mtx{};
            Semaphore sem{0};
            Latch latch{kind == SyncKind::LatchArrive ? uint64_t{2} : uint64_t{1}};
            Latch started{1};
            Latch done{1};
            if(kind == SyncKind::MutexWait) {
                mtx.lock();
            }

            helper_wait_ctx ctx{};
            ctx.kind = kind;
            ctx.mode = mode;
            ctx.mtx = &mtx;
            ctx.sem = &sem;
            ctx.latch = &latch;
            ctx.started = &started;
            ctx.done = &done;
            g_helper_slot_a = &ctx;

            proc::Thread* const helper = proc::kernel_proc()->create_kernel_thread(&helper_entry_a);
            sched::enqueue(helper);
            started.wait();

            const proc::ThreadState want_state = expected_blocked_state(mode);
            KTEST_ASSERT(
                ktest::wait_with_yield([&]() noexcept { return helper->state() == want_state; }));

            if(mode == sched::SleepMode::Interruptible) {
                sched::interrupt(helper, sched::InterruptKind::Signal);
                done.wait();
                KTEST_EXPECT(!ctx.acquired.load(std::memory_order_acquire));
            } else if(mode == sched::SleepMode::Killable) {
                sched::interrupt(helper, sched::InterruptKind::Signal);
                yield_rounds(3);
                KTEST_EXPECT_EQ(helper->state(), proc::ThreadState::BlockedKillable);
                KTEST_EXPECT(!ctx.returned.load(std::memory_order_acquire));

                sched::interrupt(helper, sched::InterruptKind::Kill);
                done.wait();
                KTEST_EXPECT(!ctx.acquired.load(std::memory_order_acquire));
            } else {
                sched::interrupt(helper, sched::InterruptKind::Signal);
                sched::interrupt(helper, sched::InterruptKind::Kill);
                yield_rounds(3);
                KTEST_EXPECT_EQ(helper->state(), proc::ThreadState::Blocked);
                KTEST_EXPECT(!ctx.returned.load(std::memory_order_acquire));

                if(kind == SyncKind::MutexWait) {
                    mtx.unlock();
                } else if(kind == SyncKind::SemWait) {
                    sem.release();
                } else {
                    latch.count_down();
                }
                done.wait();
                KTEST_EXPECT(ctx.acquired.load(std::memory_order_acquire));
            }

            if(kind == SyncKind::MutexWait) {
                if(mode != sched::SleepMode::Uninterruptible) {
                    // Runner still holds mtx; helper aborted without stealing ownership.
                    KTEST_EXPECT(!mtx.try_lock());
                    mtx.unlock();
                }
                KTEST_EXPECT(mtx.try_lock());
                mtx.unlock();
            } else if(kind == SyncKind::LatchArrive && mode != sched::SleepMode::Uninterruptible) {
                KTEST_EXPECT(!latch.try_wait());
                latch.count_down();
                KTEST_EXPECT(latch.try_wait());
            }

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));
            g_helper_slot_a = nullptr;
        };

        for(SyncKind kind:
            {SyncKind::MutexWait, SyncKind::SemWait, SyncKind::LatchWait, SyncKind::LatchArrive}) {
            run_blocked_case(kind, sched::SleepMode::Interruptible);
            run_blocked_case(kind, sched::SleepMode::Killable);
            run_blocked_case(kind, sched::SleepMode::Uninterruptible);
        }
    }

    [[= ktest::test]] static void handoff_interrupt_strategy_2b() {
        const size_t kthreads_before = proc::kernel_proc()->thread_count();

        // Case 1: Mutex handoff interrupted -> Strategy 2b forwards ownership to next waiter.
        {
            Mutex mtx{};
            mtx.lock();
            Latch s1{1};
            Latch s2{1};
            Latch d1{1};
            Latch d2{1};
            std::atomic<uint64_t> cs_count{0};

            helper_wait_ctx c1{};
            c1.kind = SyncKind::MutexWait;
            c1.mode = sched::SleepMode::Interruptible;
            c1.mtx = &mtx;
            c1.started = &s1;
            c1.done = &d1;
            c1.cs_counter = &cs_count;

            helper_wait_ctx c2{};
            c2.kind = SyncKind::MutexWait;
            c2.mode = sched::SleepMode::Uninterruptible;
            c2.mtx = &mtx;
            c2.started = &s2;
            c2.done = &d2;
            c2.cs_counter = &cs_count;

            g_helper_slot_a = &c1;
            g_helper_slot_b = &c2;

            proc::Thread* const t1 = proc::kernel_proc()->create_kernel_thread(&helper_entry_a);
            sched::enqueue(t1);
            s1.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return t1->state() == proc::ThreadState::BlockedInterruptible; }));

            proc::Thread* const t2 = proc::kernel_proc()->create_kernel_thread(&helper_entry_b);
            sched::enqueue(t2);
            s2.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return t2->state() == proc::ThreadState::Blocked; }));

            // On the same hart with interrupts masked, unlock() hands ownership to
            // t1 and marks it Ready; immediately flag Signal before t1 runs so t1
            // observes handed_off == true + pending interrupt and executes 2b.
            {
                IntrGuard intr_guard{};
                mtx.unlock();
                sched::interrupt(t1, sched::InterruptKind::Signal);
            }

            d1.wait();
            d2.wait();
            KTEST_EXPECT(!c1.acquired.load(std::memory_order_acquire));
            KTEST_EXPECT(c2.acquired.load(std::memory_order_acquire));
            KTEST_EXPECT_EQ(cs_count.load(std::memory_order_acquire), uint64_t{1});
            KTEST_EXPECT(mtx.try_lock());
            mtx.unlock();

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));
            g_helper_slot_a = nullptr;
            g_helper_slot_b = nullptr;
        }

        // Case 2: Mutex handoff interrupted with NO other waiter -> ownership released cleanly.
        {
            Mutex mtx{};
            mtx.lock();
            Latch s1{1};
            Latch d1{1};
            std::atomic<uint64_t> cs_count{0};

            helper_wait_ctx c1{};
            c1.kind = SyncKind::MutexWait;
            c1.mode = sched::SleepMode::Interruptible;
            c1.mtx = &mtx;
            c1.started = &s1;
            c1.done = &d1;
            c1.cs_counter = &cs_count;
            g_helper_slot_a = &c1;

            proc::Thread* const t1 = proc::kernel_proc()->create_kernel_thread(&helper_entry_a);
            sched::enqueue(t1);
            s1.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return t1->state() == proc::ThreadState::BlockedInterruptible; }));

            {
                IntrGuard intr_guard{};
                mtx.unlock();
                sched::interrupt(t1, sched::InterruptKind::Signal);
            }

            d1.wait();
            KTEST_EXPECT(!c1.acquired.load(std::memory_order_acquire));
            KTEST_EXPECT_EQ(cs_count.load(std::memory_order_acquire), uint64_t{0});
            KTEST_EXPECT(mtx.try_lock());
            mtx.unlock();

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));
            g_helper_slot_a = nullptr;
        }

        // Case 3: Semaphore handoff interrupted -> Strategy 2b forwards permit to next waiter.
        {
            Semaphore sem{0};
            Latch s1{1};
            Latch s2{1};
            Latch d1{1};
            Latch d2{1};
            std::atomic<uint64_t> cs_count{0};

            helper_wait_ctx c1{};
            c1.kind = SyncKind::SemWait;
            c1.mode = sched::SleepMode::Interruptible;
            c1.sem = &sem;
            c1.started = &s1;
            c1.done = &d1;
            c1.cs_counter = &cs_count;

            helper_wait_ctx c2{};
            c2.kind = SyncKind::SemWait;
            c2.mode = sched::SleepMode::Uninterruptible;
            c2.sem = &sem;
            c2.started = &s2;
            c2.done = &d2;
            c2.cs_counter = &cs_count;

            g_helper_slot_a = &c1;
            g_helper_slot_b = &c2;

            proc::Thread* const t1 = proc::kernel_proc()->create_kernel_thread(&helper_entry_a);
            sched::enqueue(t1);
            s1.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return t1->state() == proc::ThreadState::BlockedInterruptible; }));

            proc::Thread* const t2 = proc::kernel_proc()->create_kernel_thread(&helper_entry_b);
            sched::enqueue(t2);
            s2.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return t2->state() == proc::ThreadState::Blocked; }));

            {
                IntrGuard intr_guard{};
                sem.release();
                sched::interrupt(t1, sched::InterruptKind::Signal);
            }

            d1.wait();
            d2.wait();
            KTEST_EXPECT(!c1.acquired.load(std::memory_order_acquire));
            KTEST_EXPECT(c2.acquired.load(std::memory_order_acquire));
            KTEST_EXPECT_EQ(cs_count.load(std::memory_order_acquire), uint64_t{1});
            KTEST_EXPECT(!sem.try_acquire());

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));
            g_helper_slot_a = nullptr;
            g_helper_slot_b = nullptr;
        }

        // Case 4: Semaphore handoff interrupted with NO other waiter -> permit restored to count.
        {
            Semaphore sem{0};
            Latch s1{1};
            Latch d1{1};

            helper_wait_ctx c1{};
            c1.kind = SyncKind::SemWait;
            c1.mode = sched::SleepMode::Interruptible;
            c1.sem = &sem;
            c1.started = &s1;
            c1.done = &d1;
            g_helper_slot_a = &c1;

            proc::Thread* const t1 = proc::kernel_proc()->create_kernel_thread(&helper_entry_a);
            sched::enqueue(t1);
            s1.wait();
            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return t1->state() == proc::ThreadState::BlockedInterruptible; }));

            {
                IntrGuard intr_guard{};
                sem.release();
                sched::interrupt(t1, sched::InterruptKind::Signal);
            }

            d1.wait();
            KTEST_EXPECT(!c1.acquired.load(std::memory_order_acquire));
            KTEST_EXPECT(sem.try_acquire());
            KTEST_EXPECT(!sem.try_acquire());

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));
            g_helper_slot_a = nullptr;
        }
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_interrupt_vs_wake_stress() {
        constexpr size_t ROUNDS = 4;

        for(size_t r = 0; r < ROUNDS; ++r) {
            if(cpuid() == 0) {
                // Stack-allocated primitives destroyed immediately upon returning
                // from wait_interruptible() / acquire_interruptible() exercise
                // finish_wait()'s lock barrier against concurrent SMP wakers.
                Latch stack_latch{1};
                Semaphore stack_sem{0};
                this->smp_stress_latch = &stack_latch;
                this->smp_stress_sem = &stack_sem;
                this->smp_stress_waiter.store(sched::current(), std::memory_order_release);

                KTEST_BARRIER();
                const bool latch_ok = stack_latch.wait_interruptible();
                sched::current()->clear_interrupt_flags(proc::INTERRUPT_SIGNAL);
                if(latch_ok) {
                    KTEST_EXPECT(stack_latch.try_wait());
                }

                const bool sem_ok = stack_sem.acquire_interruptible();
                sched::current()->clear_interrupt_flags(proc::INTERRUPT_SIGNAL);
                if(sem_ok) {
                    KTEST_EXPECT(!stack_sem.try_acquire());
                } else {
                    // Permit must either still be in stack_sem or not yet released.
                    (void)stack_sem.try_acquire();
                }

                KTEST_BARRIER();
                this->smp_stress_waiter.store(nullptr, std::memory_order_release);
                this->smp_stress_latch = nullptr;
                this->smp_stress_sem = nullptr;
            } else {
                KTEST_BARRIER();
                proc::Thread* const waiter =
                    this->smp_stress_waiter.load(std::memory_order_acquire);
                if(cpuid() == 1) {
                    this->smp_stress_latch->count_down();
                    this->smp_stress_sem->release();
                } else {
                    sched::interrupt(waiter, sched::InterruptKind::Signal);
                }
                KTEST_BARRIER();
            }
            KTEST_BARRIER();
        }
    }
};

static_assert(sizeof(SyncSuite) <= 2048);
KTEST_SUITE(SyncSuite);

}  // namespace
