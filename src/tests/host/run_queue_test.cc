#include <atomic>
#include <cstdint>
#include <type_traits>

#include "sched/run_queue.h"
#include "sched/sleep_mode.h"
#include "sched/thread_state.h"
#include "util/list.h"
#include <gtest/gtest.h>

namespace {

struct NoopLock {
    bool held = false;

    void lock() noexcept {
        SEELE_ASSERT(!held, "NoopLock: recursive lock");
        held = true;
    }

    void unlock() noexcept {
        SEELE_ASSERT(held, "NoopLock: unlock without lock");
        held = false;
    }
};

class FakeThread {
public:
    FakeThread() noexcept = default;

    [[nodiscard]] sched::ThreadState
        state(std::memory_order order = std::memory_order_acquire) const noexcept {
        return m_state.load(order);
    }

    void set_state(sched::ThreadState next,
                   std::memory_order order = std::memory_order_release) noexcept {
        m_state.store(next, order);
    }

    [[nodiscard]] uint64_t
        bound_hart(std::memory_order order = std::memory_order_acquire) const noexcept {
        return m_bound_hart.load(order);
    }

    void bind_hart(uint64_t cpu_id, std::memory_order order = std::memory_order_release) noexcept {
        m_bound_hart.store(cpu_id, order);
    }

    [[nodiscard]] bool
        has_pending_interrupt(sched::SleepMode mode,
                              std::memory_order order = std::memory_order_acquire) const noexcept {
        const uint32_t mask = sched::interrupt_mask(mode);
        return mask != 0 && (m_interrupt_flags.load(order) & mask) != 0;
    }

    void set_interrupt_flag(uint32_t bits,
                            std::memory_order order = std::memory_order_seq_cst) noexcept {
        m_interrupt_flags.fetch_or(bits, order);
    }

    void clear_interrupt_flags(uint32_t bits,
                               std::memory_order order = std::memory_order_release) noexcept {
        m_interrupt_flags.fetch_and(~bits, order);
    }

private:
    std::atomic<sched::ThreadState> m_state{sched::ThreadState::Created};
    std::atomic<uint32_t> m_interrupt_flags{0};
    std::atomic<uint64_t> m_bound_hart{sched::UNBOUND_HART};
    IntrusiveLink<FakeThread> m_sched_link{};

public:
    using SchedList = MemberIntrusiveList<FakeThread, &FakeThread::m_sched_link>;
};

using TestRunQueue = sched::RunQueue<FakeThread, NoopLock>;

static_assert(sched::basic_lockable<NoopLock>);
static_assert(sched::schedulable_thread<FakeThread>);
static_assert(std::is_trivially_destructible_v<TestRunQueue>);

constinit TestRunQueue g_static_rq{};

TEST(RunQueueTest, EnqueueBeforeBindIdleAndFifoReschedule) {
    (void)g_static_rq;
    TestRunQueue rq;
    FakeThread idle;
    FakeThread t1;
    FakeThread t2;

    // Boot order: worker threads may be enqueued before bind_idle().
    rq.enqueue(t1, 0);
    rq.enqueue(t2, 0);
    EXPECT_EQ(t1.state(), sched::ThreadState::Ready);
    EXPECT_EQ(t1.bound_hart(), uint64_t{0});
    EXPECT_EQ(t2.state(), sched::ThreadState::Ready);
    EXPECT_EQ(t2.bound_hart(), uint64_t{0});

    rq.bind_idle(idle, 0);
    EXPECT_EQ(rq.current(), &idle);
    EXPECT_TRUE(rq.is_idle(idle));
    EXPECT_FALSE(rq.is_idle(t1));
    EXPECT_EQ(idle.state(), sched::ThreadState::Running);
    EXPECT_EQ(idle.bound_hart(), uint64_t{0});

    // Idle yields to t1 without entering the ready queue.
    const auto p1 = rq.commit_reschedule(0);
    ASSERT_TRUE(static_cast<bool>(p1));
    EXPECT_EQ(p1.from, &idle);
    EXPECT_EQ(p1.to, &t1);
    EXPECT_EQ(idle.state(), sched::ThreadState::Ready);
    EXPECT_EQ(t1.state(), sched::ThreadState::Running);
    EXPECT_EQ(rq.current(), &t1);

    // t1 <-> t2 FIFO round-robin; idle is never chosen while ready is non-empty.
    const auto p2 = rq.commit_reschedule(0);
    ASSERT_TRUE(static_cast<bool>(p2));
    EXPECT_EQ(p2.from, &t1);
    EXPECT_EQ(p2.to, &t2);
    EXPECT_EQ(t1.state(), sched::ThreadState::Ready);
    EXPECT_EQ(t2.state(), sched::ThreadState::Running);

    const auto p3 = rq.commit_reschedule(0);
    ASSERT_TRUE(static_cast<bool>(p3));
    EXPECT_EQ(p3.from, &t2);
    EXPECT_EQ(p3.to, &t1);

    // Put t2 to sleep, then reschedule t1 with an empty ready queue -> no switch.
    const auto p4 = rq.commit_reschedule(0);
    ASSERT_TRUE(static_cast<bool>(p4));
    EXPECT_EQ(p4.to, &t2);
    ASSERT_TRUE(rq.prepare_sleep(sched::SleepMode::Uninterruptible, 0));
    const auto sleep_plan = rq.commit_sleep(0);
    ASSERT_TRUE(static_cast<bool>(sleep_plan));
    EXPECT_EQ(sleep_plan.from, &t2);
    EXPECT_EQ(sleep_plan.to, &t1);

    const auto p5 = rq.commit_reschedule(0);
    EXPECT_FALSE(static_cast<bool>(p5));
    EXPECT_EQ(rq.current(), &t1);
    EXPECT_EQ(t1.state(), sched::ThreadState::Running);
}

TEST(RunQueueTest, TwoPhaseSleepEarlyWakeAndBlockedWake) {
    TestRunQueue rq;
    FakeThread idle;
    FakeThread worker;

    rq.bind_idle(idle, 2);
    rq.enqueue(worker, 2);
    ASSERT_TRUE(static_cast<bool>(rq.commit_reschedule(2)));
    EXPECT_EQ(rq.current(), &worker);

    // Early wake before commit_sleep(): Blocking -> Running, commit_sleep is a no-op.
    ASSERT_TRUE(rq.prepare_sleep(sched::SleepMode::Uninterruptible, 2));
    EXPECT_EQ(worker.state(), sched::ThreadState::Blocking);
    rq.wake(worker);
    EXPECT_EQ(worker.state(), sched::ThreadState::Running);
    const auto early = rq.commit_sleep(2);
    EXPECT_FALSE(static_cast<bool>(early));
    EXPECT_EQ(rq.current(), &worker);

    // Full sleep: falls back to idle, then wake() moves Blocked -> Ready.
    ASSERT_TRUE(rq.prepare_sleep(sched::SleepMode::Uninterruptible, 2));
    const auto sleep_plan = rq.commit_sleep(2);
    ASSERT_TRUE(static_cast<bool>(sleep_plan));
    EXPECT_EQ(sleep_plan.from, &worker);
    EXPECT_EQ(sleep_plan.to, &idle);
    EXPECT_EQ(worker.state(), sched::ThreadState::Blocked);
    EXPECT_EQ(rq.current(), &idle);

    rq.wake(worker);
    EXPECT_EQ(worker.state(), sched::ThreadState::Ready);

    const auto resume_plan = rq.commit_reschedule(2);
    ASSERT_TRUE(static_cast<bool>(resume_plan));
    EXPECT_EQ(resume_plan.from, &idle);
    EXPECT_EQ(resume_plan.to, &worker);
    EXPECT_EQ(worker.state(), sched::ThreadState::Running);
}

TEST(RunQueueTest, InterruptibilityMatrix) {
    TestRunQueue rq;
    FakeThread idle;
    FakeThread worker;

    rq.bind_idle(idle, 1);
    rq.enqueue(worker, 1);
    ASSERT_TRUE(static_cast<bool>(rq.commit_reschedule(1)));

    // 1. Pre-armed Signal: blocks Interruptible, ignored by Killable and Uninterruptible.
    worker.set_interrupt_flag(sched::INTERRUPT_SIGNAL);
    EXPECT_FALSE(rq.prepare_sleep(sched::SleepMode::Interruptible, 1));
    EXPECT_EQ(worker.state(), sched::ThreadState::Running);

    EXPECT_TRUE(rq.prepare_sleep(sched::SleepMode::Killable, 1));
    EXPECT_EQ(worker.state(), sched::ThreadState::BlockingKillable);
    rq.wake(worker);
    EXPECT_FALSE(static_cast<bool>(rq.commit_sleep(1)));

    EXPECT_TRUE(rq.prepare_sleep(sched::SleepMode::Uninterruptible, 1));
    rq.wake(worker);
    EXPECT_FALSE(static_cast<bool>(rq.commit_sleep(1)));

    // 2. Early interrupt during BlockingKillable: Signal ignored, Kill wakes.
    ASSERT_TRUE(rq.prepare_sleep(sched::SleepMode::Killable, 1));
    rq.interrupt(worker, sched::InterruptKind::Signal);
    EXPECT_EQ(worker.state(), sched::ThreadState::BlockingKillable);
    rq.interrupt(worker, sched::InterruptKind::Kill);
    EXPECT_EQ(worker.state(), sched::ThreadState::Running);
    EXPECT_FALSE(static_cast<bool>(rq.commit_sleep(1)));
    worker.clear_interrupt_flags(sched::INTERRUPT_SIGNAL | sched::INTERRUPT_KILL);

    // 3. Blocked interrupt during BlockedKillable: Signal ignored, Kill moves to Ready.
    ASSERT_TRUE(rq.prepare_sleep(sched::SleepMode::Killable, 1));
    ASSERT_TRUE(static_cast<bool>(rq.commit_sleep(1)));
    EXPECT_EQ(worker.state(), sched::ThreadState::BlockedKillable);

    rq.interrupt(worker, sched::InterruptKind::Signal);
    EXPECT_EQ(worker.state(), sched::ThreadState::BlockedKillable);
    rq.interrupt(worker, sched::InterruptKind::Kill);
    EXPECT_EQ(worker.state(), sched::ThreadState::Ready);
    worker.clear_interrupt_flags(sched::INTERRUPT_SIGNAL | sched::INTERRUPT_KILL);
    ASSERT_TRUE(static_cast<bool>(rq.commit_reschedule(1)));

    // 4. Uninterruptible Blocked ignores Kill.
    ASSERT_TRUE(rq.prepare_sleep(sched::SleepMode::Uninterruptible, 1));
    ASSERT_TRUE(static_cast<bool>(rq.commit_sleep(1)));
    rq.interrupt(worker, sched::InterruptKind::Kill);
    EXPECT_EQ(worker.state(), sched::ThreadState::Blocked);
}

TEST(RunQueueTest, ExitAndTakeDying) {
    TestRunQueue rq;
    FakeThread idle;
    FakeThread worker;

    EXPECT_EQ(rq.take_dying(), nullptr);
    rq.bind_idle(idle, 0);
    rq.enqueue(worker, 0);
    ASSERT_TRUE(static_cast<bool>(rq.commit_reschedule(0)));

    const auto exit_plan = rq.commit_exit(0);
    ASSERT_TRUE(static_cast<bool>(exit_plan));
    EXPECT_EQ(exit_plan.from, &worker);
    EXPECT_EQ(exit_plan.to, &idle);
    EXPECT_EQ(worker.state(), sched::ThreadState::Exiting);
    EXPECT_EQ(rq.current(), &idle);

    EXPECT_EQ(rq.take_dying(), &worker);
    EXPECT_EQ(rq.take_dying(), nullptr);
}

TEST(RunQueueTest, InvalidTransitionsAssert) {
    TestRunQueue rq;
    FakeThread idle;
    FakeThread worker;

    rq.bind_idle(idle, 0);
    EXPECT_DEATH((void)rq.prepare_sleep(sched::SleepMode::Uninterruptible, 0),
                 "called from the idle thread");
    EXPECT_DEATH((void)rq.commit_exit(0), "called from the idle thread");

    rq.enqueue(worker, 0);
    EXPECT_DEATH(rq.enqueue(worker, 0), "not newly created");
    ASSERT_TRUE(static_cast<bool>(rq.commit_reschedule(0)));
    worker.set_state(sched::ThreadState::Ready);
    EXPECT_DEATH((void)rq.commit_sleep(0), "requires prepare_sleep");
    worker.set_state(sched::ThreadState::Running);

    FakeThread worker2;
    rq.enqueue(worker2, 0);
    ASSERT_TRUE(static_cast<bool>(rq.commit_exit(0)));
    // worker2 is now Running; exiting again before take_dying() must assert.
    EXPECT_DEATH((void)rq.commit_exit(0), "previous dying thread was not reaped");
}

}  // namespace
