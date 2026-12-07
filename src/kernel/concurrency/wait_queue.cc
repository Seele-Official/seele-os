#include "concurrency/wait_queue.h"

#include "panic.h"
#include "riscv.h"
#include "sched/schedule.h"

sched::SleepTicket WaitQueue::prepare_wait(waiter& entry, sched::SleepMode mode) noexcept {
    SEELE_ASSERT(!riscv::is_intr_on(), "WaitQueue::prepare_wait() with interrupts enabled");
    SEELE_ASSERT(entry.next == nullptr && entry.prev == nullptr,
                 "WaitQueue::prepare_wait(): waiter is already linked");

    entry.woken = false;
    // Mark Blocking* before exposing `entry` on the queue so any concurrent
    // waker that acquires the enclosing lock observes Blocking* (or Blocked*),
    // never Running.
    sched::SleepTicket ticket = sched::prepare_sleep(mode);
    if(!ticket) {
        return ticket;
    }

    entry.thread = sched::current();
    m_waiters.push_back(&entry);
    return ticket;
}

proc::Thread* WaitQueue::pop_one() noexcept {
    waiter* entry = m_waiters.pop_front();
    if(entry == nullptr) {
        return nullptr;
    }

    proc::Thread* thread = entry->thread;
    entry->thread = nullptr;
    entry->woken = true;
    SEELE_ASSERT(thread != nullptr, "WaitQueue::pop_one(): waiter has no thread");
    return thread;
}

bool WaitQueue::wake_one() noexcept {
    proc::Thread* const thread = pop_one();
    if(thread == nullptr) {
        return false;
    }
    sched::wake(thread);
    return true;
}

void WaitQueue::wake_all() noexcept {
    while(proc::Thread* thread = pop_one()) {
        sched::wake(thread);
    }
}

bool WaitQueue::finish_wait(waiter& entry) noexcept {
    if(entry.woken) {
        SEELE_ASSERT(entry.next == nullptr && entry.prev == nullptr,
                     "WaitQueue::finish_wait(): woken waiter still linked");
        return true;
    }

    SEELE_ASSERT(entry.next != nullptr && entry.prev != nullptr,
                 "WaitQueue::finish_wait(): un-woken waiter is not linked");
    m_waiters.erase(&entry);
    entry.thread = nullptr;
    return false;
}
