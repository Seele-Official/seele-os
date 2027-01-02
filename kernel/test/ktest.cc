#include "test/ktest.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "arch/timer.h"
#include "concurrency/intr_guard.h"
#include "concurrency/spinlock.h"
#include "dev/power.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "mm/heap.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "platform/platform.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"
#include "uapi/syscall.h"
#include "util/enum.h"
#include "util/lock_guard.h"
#include "util/result.h"

namespace ktest {
namespace {

extern "C" {
    extern const suite_desc __ktest_suites_start[];
    extern const suite_desc __ktest_suites_end[];
}

constexpr uint64_t DEFAULT_TIMEBASE_HZ = 10'000'000;
constexpr uint64_t WORKER_STARTUP_TIMEOUT_MS = 5000;
constexpr uint32_t DEFAULT_CASE_TIMEOUT_MS = 15'000;
constexpr uint64_t REAP_SETTLE_TIMEOUT_MS = 50;

constexpr size_t MAX_CASES = 512;
constexpr size_t MAX_RECORDED_FAILURES = 64;
constexpr size_t TOP_SLOW_COUNT = 5;

struct resolved_case {
    test_case tc{};
    size_t order = 0;
};

struct smp_dispatch_state {
    const resolved_case* rc = nullptr;
    size_t online_harts = 1;
    uint64_t deadline_ticks = 0;
};

struct resource_snapshot {
    size_t free_pages = 0;
    heap::heap_stats heap{};
    vm::k::runtime_stats vm{};
    size_t user_procs = 0;
    size_t kthreads = 0;
};

struct leak_deltas {
    int64_t phys_pages = 0;
    int64_t heap_objects = 0;
    int64_t kstacks = 0;
    int64_t user_procs = 0;
    int64_t kthreads = 0;

    [[nodiscard]] bool has_unexpected(LeakKind allowed) const noexcept {
        if(phys_pages > 0 && !has_flag(allowed, LeakKind::Pages)) {
            return true;
        }
        if(heap_objects > 0 && !has_flag(allowed, LeakKind::Heap)) {
            return true;
        }
        if(kstacks > 0 && !has_flag(allowed, LeakKind::KStacks)) {
            return true;
        }
        if(user_procs > 0 && !has_flag(allowed, LeakKind::Procs)) {
            return true;
        }
        if(kthreads > 0 && !has_flag(allowed, LeakKind::Threads)) {
            return true;
        }
        return false;
    }
};

struct trace_stack {
    FixedString<TRACE_MSG_CAPACITY> entries[TRACE_STACK_DEPTH]{};
    size_t depth = 0;
};

// Per-hart worker coordination kept entirely in shared `.bss`, avoiding
// reliance on higher-level wait primitives inside the test harness itself.
struct worker_slot {
    Spinlock lock{};
    proc::Thread* thread = nullptr;
    bool run_requested = false;
};

worker_slot g_workers[MAX_HARTS];
std::atomic<size_t> g_workers_ready{0};
std::atomic<size_t> g_workers_done{0};

std::atomic<const resolved_case*> g_active_case{nullptr};
std::atomic<void*> g_shared_fixture{nullptr};
Context g_context{};

panic_trap* g_panic_traps[MAX_HARTS]{};
trace_stack g_traces[MAX_HARTS]{};

// Serializes `[FAIL]` lines and their following `[TRACE]` frames across harts
// and guards `g_fail_buf`. Lock order: `g_fail_print_lock` -> `console` lock.
// Never acquired from UART IRQs or panic emergency paths.
Spinlock g_fail_print_lock{};
char g_fail_buf[768]{};

resolved_case g_all_cases[MAX_CASES]{};
size_t g_all_case_count = 0;

[[nodiscard]] uint64_t timebase_hz() noexcept {
    const uint64_t hz = timer::frequency();
    return hz != 0 ? hz : DEFAULT_TIMEBASE_HZ;
}

[[nodiscard]] uint64_t ms_to_ticks(uint64_t ms) noexcept {
    return (ms * timebase_hz()) / 1000;
}

[[nodiscard]] uint64_t ticks_to_ms(uint64_t ticks) noexcept {
    return (ticks * 1000) / timebase_hz();
}

void reset_hart_traces() noexcept {
    const uint64_t self = cpuid();
    if(self < MAX_HARTS) {
        g_traces[self].depth = 0;
    }
}

// Caller must hold `g_fail_print_lock`.
void print_active_traces_locked() noexcept {
    const uint64_t self = cpuid();
    if(self >= MAX_HARTS) {
        return;
    }
    const trace_stack& stack = g_traces[self];
    for(size_t i = 0; i < stack.depth; ++i) {
        println("  [TRACE] (hart {}): {}", self, stack.entries[i].view());
    }
}

void wake_worker(size_t hart) noexcept {
    proc::Thread* target = nullptr;
    {
        LockGuard guard{g_workers[hart].lock};
        g_workers[hart].run_requested = true;
        target = g_workers[hart].thread;
    }
    sched::wake(target);
}

[[nodiscard]] std::span<const suite_desc> registered_suites() noexcept {
    const auto begin = reinterpret_cast<uintptr_t>(__ktest_suites_start);
    const auto end = reinterpret_cast<uintptr_t>(__ktest_suites_end);
    SEELE_ASSERT(end >= begin && (end - begin) % sizeof(suite_desc) == 0,
                 "ktest: misaligned .ktest_suites bounds [{:#x}, {:#x})",
                 begin,
                 end);
    return {__ktest_suites_start, static_cast<size_t>((end - begin) / sizeof(suite_desc))};
}

void collect_and_sort_cases() noexcept {
    g_all_case_count = 0;

    for(const suite_desc& sd: registered_suites()) {
        for(size_t i = 0; i < sd.count; ++i) {
            SEELE_ASSERT(g_all_case_count < MAX_CASES,
                         "ktest: registered case count exceeds MAX_CASES ({})",
                         MAX_CASES);
            g_all_cases[g_all_case_count] = resolved_case{
                .tc = sd.cases[i],
                .order = g_all_case_count,
            };
            ++g_all_case_count;
        }
    }

    // Deterministic insertion sort by `(suite, original registration order)`.
    auto comes_before = [](const resolved_case& a, const resolved_case& b) noexcept {
        const std::string_view sa{a.tc.suite};
        const std::string_view sb{b.tc.suite};
        if(sa != sb) {
            return sa < sb;
        }
        return a.order < b.order;
    };

    for(size_t i = 1; i < g_all_case_count; ++i) {
        const resolved_case key = g_all_cases[i];
        size_t j = i;
        while(j > 0 && comes_before(key, g_all_cases[j - 1])) {
            g_all_cases[j] = g_all_cases[j - 1];
            --j;
        }
        g_all_cases[j] = key;
    }

    // Verify no two registered cases share `(suite, name)` across all suites.
    for(size_t i = 0; i < g_all_case_count; ++i) {
        const std::string_view suite_i{g_all_cases[i].tc.suite};
        const std::string_view name_i{g_all_cases[i].tc.name};
        for(size_t j = i + 1; j < g_all_case_count; ++j) {
            if(std::string_view{g_all_cases[j].tc.suite} != suite_i) {
                break;
            }
            SEELE_ASSERT(std::string_view{g_all_cases[j].tc.name} != name_i,
                         "ktest: duplicate test case {}.{}",
                         suite_i,
                         name_i);
        }
    }
}

void verify_hart_postconditions(const test_case& tc) noexcept {
    SEELE_ASSERT(Spinlock::held_depth() == 0,
                 "ktest: {}.{} leaked {} held spinlock(s) on hart {}",
                 tc.suite,
                 tc.name,
                 Spinlock::held_depth(),
                 cpuid());
    SEELE_ASSERT(riscv::is_intr_on(),
                 "ktest: {}.{} left S-mode interrupts disabled on hart {}",
                 tc.suite,
                 tc.name,
                 cpuid());
    const uint64_t self = cpuid();
    if(self < MAX_HARTS) {
        g_traces[self].depth = 0;
    }
}

[[nodiscard]] size_t wait_for_workers() noexcept {
    const size_t discovered = platform::info().harts().size();
    const size_t online_target =
        discovered == 0 ? 1 : (discovered < MAX_HARTS ? discovered : MAX_HARTS);
    const size_t expected_workers = online_target - 1;
    if(expected_workers == 0) {
        return 1;
    }

    const uint64_t deadline =
        riscv::csrr(riscv::registers::time) + ms_to_ticks(WORKER_STARTUP_TIMEOUT_MS);
    while(g_workers_ready.load(std::memory_order_acquire) < expected_workers) {
        if(riscv::csrr(riscv::registers::time) >= deadline) {
            SEELE_PANIC("ktest: timed out waiting for secondary workers ({}/{})",
                        g_workers_ready.load(std::memory_order_relaxed),
                        expected_workers);
        }
    }
    return online_target;
}

[[nodiscard]] resource_snapshot take_resource_snapshot() noexcept {
    return resource_snapshot{
        .free_pages = phymem::free_pages(),
        .heap = heap::stats(),
        .vm = vm::k::stats(),
        .user_procs = proc::user_process_count(),
        .kthreads = proc::kernel_proc()->thread_count(),
    };
}

[[nodiscard]] leak_deltas compute_leak_deltas(const resource_snapshot& before,
                                              const resource_snapshot& after) noexcept {
    const int64_t free_drop =
        static_cast<int64_t>(before.free_pages) - static_cast<int64_t>(after.free_pages);
    const int64_t perm_growth = static_cast<int64_t>(after.vm.permanent_pages) -
                                static_cast<int64_t>(before.vm.permanent_pages);
    return leak_deltas{
        .phys_pages = free_drop - perm_growth,
        .heap_objects = static_cast<int64_t>(after.heap.live_objects) -
                        static_cast<int64_t>(before.heap.live_objects),
        .kstacks = static_cast<int64_t>(after.vm.live_kstacks) -
                   static_cast<int64_t>(before.vm.live_kstacks),
        .user_procs =
            static_cast<int64_t>(after.user_procs) - static_cast<int64_t>(before.user_procs),
        .kthreads = static_cast<int64_t>(after.kthreads) - static_cast<int64_t>(before.kthreads),
    };
}

void check_resource_leaks(const resource_snapshot& before, const test_case& tc) noexcept {
    resource_snapshot after = take_resource_snapshot();
    leak_deltas deltas = compute_leak_deltas(before, after);

    // On SMP, an exited thread's `reap_thread()` on another hart may finish a
    // few microseconds after `wait()` or a latch returns. Give deferred
    // reclamation a brief window before reporting a leak.
    if(deltas.has_unexpected(tc.allow_leak)) {
        const uint64_t settle_deadline =
            riscv::csrr(riscv::registers::time) + ms_to_ticks(REAP_SETTLE_TIMEOUT_MS);
        while(deltas.has_unexpected(tc.allow_leak) &&
              riscv::csrr(riscv::registers::time) < settle_deadline) {
            {
                IntrGuard guard{};
                sched::yield();
            }
            after = take_resource_snapshot();
            deltas = compute_leak_deltas(before, after);
        }
    }

    if(!deltas.has_unexpected(tc.allow_leak)) {
        return;
    }

    char buf[256]{};
    detail::BufferSink sink{buf};
    (void)format_to(sink, "resource leak in {}.{}:", tc.suite, tc.name);
    if(deltas.phys_pages > 0 && !has_flag(tc.allow_leak, LeakKind::Pages)) {
        (void)format_to(sink, " pages=+{}", deltas.phys_pages);
    }
    if(deltas.heap_objects > 0 && !has_flag(tc.allow_leak, LeakKind::Heap)) {
        (void)format_to(sink, " heap_objs=+{}", deltas.heap_objects);
    }
    if(deltas.kstacks > 0 && !has_flag(tc.allow_leak, LeakKind::KStacks)) {
        (void)format_to(sink, " kstacks=+{}", deltas.kstacks);
    }
    if(deltas.user_procs > 0 && !has_flag(tc.allow_leak, LeakKind::Procs)) {
        (void)format_to(sink, " user_procs=+{}", deltas.user_procs);
    }
    if(deltas.kthreads > 0 && !has_flag(tc.allow_leak, LeakKind::Threads)) {
        (void)format_to(sink, " kthreads=+{}", deltas.kthreads);
    }
    g_context.fail_message(sink.view(), std::source_location::current());
}

void run_case_body(const resolved_case& rc, void* fixture) noexcept {
    rc.tc.run(fixture);
}

void dispatch_smp_all_harts(void* fixture, void* raw_ctx) noexcept {
    if(g_context.aborted()) {
        return;
    }

    const auto* const state = static_cast<const smp_dispatch_state*>(raw_ctx);
    const resolved_case& rc = *state->rc;
    const size_t expected_done = state->online_harts - 1;

    g_workers_done.store(0, std::memory_order_relaxed);
    g_shared_fixture.store(fixture, std::memory_order_relaxed);
    g_active_case.store(&rc, std::memory_order_release);

    for(size_t hart = 1; hart < state->online_harts; ++hart) {
        wake_worker(hart);
    }

    if(g_context.barrier()) {
        run_case_body(rc, fixture);
    }

    while(g_workers_done.load(std::memory_order_acquire) < expected_done) {
        if(riscv::csrr(riscv::registers::time) >= state->deadline_ticks) {
            SEELE_PANIC("ktest: timed out waiting for workers in {}.{}", rc.tc.suite, rc.tc.name);
        }
    }

    g_active_case.store(nullptr, std::memory_order_release);
    g_shared_fixture.store(nullptr, std::memory_order_relaxed);
}

void print_case_listing(std::string_view filter) noexcept {
    size_t matched_cases = 0;
    size_t matched_suites = 0;
    std::string_view prev_suite{};

    for(size_t i = 0; i < g_all_case_count; ++i) {
        const test_case& tc = g_all_cases[i].tc;
        if(!matches_filter(tc, filter)) {
            continue;
        }
        ++matched_cases;
        const std::string_view suite_sv{tc.suite};
        if(matched_suites == 0 || suite_sv != prev_suite) {
            ++matched_suites;
            prev_suite = suite_sv;
        }
    }

    println("[ktest] listing {} case(s) across {} suite(s):", matched_cases, matched_suites);
    for(size_t i = 0; i < g_all_case_count; ++i) {
        const test_case& tc = g_all_cases[i].tc;
        if(!matches_filter(tc, filter)) {
            continue;
        }
        char extra[192]{};
        detail::BufferSink sink{extra};
        if(tc.tag_count > 0) {
            sink.write(", tags=");
            const uint8_t count =
                tc.tag_count < MAX_TAGS ? tc.tag_count : static_cast<uint8_t>(MAX_TAGS);
            for(uint8_t t = 0; t < count; ++t) {
                if(t > 0) {
                    sink.putc(',');
                }
                if(tc.tags[t] != nullptr) {
                    sink.write(tc.tags[t]);
                }
            }
        }
        if(tc.disabled_reason != nullptr) {
            (void)format_to(sink, ", disabled: {}", tc.disabled_reason);
        }
        const char* const kind_str = tc.kind == CaseKind::Smp ? "smp" : "single";
        println("  {}.{} [{}, min_harts={}{}]",
                tc.suite,
                tc.name,
                kind_str,
                tc.min_harts,
                sink.view());
    }
}

struct slow_entry {
    const test_case* tc = nullptr;
    uint64_t elapsed_ms = 0;
};

void record_slow_case(slow_entry (&top)[TOP_SLOW_COUNT],
                      size_t& count,
                      const test_case* tc,
                      uint64_t elapsed_ms) noexcept {
    size_t pos = count;
    while(pos > 0 && elapsed_ms > top[pos - 1].elapsed_ms) {
        if(pos < TOP_SLOW_COUNT) {
            top[pos] = top[pos - 1];
        }
        --pos;
    }
    if(pos < TOP_SLOW_COUNT) {
        top[pos] = slow_entry{.tc = tc, .elapsed_ms = elapsed_ms};
        if(count < TOP_SLOW_COUNT) {
            ++count;
        }
    }
}

}  // namespace

namespace detail {

bool push_trace_formatted(std::string_view fmt, format_args args) noexcept {
    const uint64_t self = cpuid();
    if(self >= MAX_HARTS) {
        return false;
    }
    trace_stack& stack = g_traces[self];
    if(stack.depth >= TRACE_STACK_DEPTH) {
        return false;
    }
    char buf[TRACE_MSG_CAPACITY]{};
    const size_t n = vformat_to(std::span<char>{buf}, fmt, args);
    (void)stack.entries[stack.depth].assign(std::string_view{buf, n});
    ++stack.depth;
    return true;
}

void pop_trace() noexcept {
    const uint64_t self = cpuid();
    if(self >= MAX_HARTS) {
        return;
    }
    trace_stack& stack = g_traces[self];
    if(stack.depth > 0) {
        --stack.depth;
    }
}

}  // namespace detail

bool in_smp_case() noexcept {
    return g_context.is_smp();
}

void abort_current_case() noexcept {
    g_context.abort_case();
}

panic_trap* take_panic_trap() noexcept {
    const uint64_t self = cpuid();
    if(self >= MAX_HARTS || g_panic_traps[self] == nullptr) {
        return nullptr;
    }
    const bool prev_sie = riscv::is_intr_on();
    riscv::intr_off();
    panic_trap* const trap = g_panic_traps[self];
    if(trap == nullptr || trap->owner != sched::current()) {
        riscv::intr_restore(prev_sie);
        return nullptr;
    }
    g_panic_traps[self] = nullptr;
    return trap;
}

void resume_panic_trap(const panic_trap& trap) noexcept {
    ktest_longjmp(&trap.jmp, 1);
}

bool catch_panic(void (*fn)(void*) noexcept,
                 void* ctx,
                 FixedString<PANIC_MSG_CAPACITY>& out_msg) noexcept {
    SEELE_ASSERT(!in_smp_case(), "ktest::catch_panic: cannot be used inside an SMP test case");
    SEELE_ASSERT(Spinlock::held_depth() == 0,
                 "ktest::catch_panic: cannot install panic trap while holding spinlock(s)");

    const uint64_t self = cpuid();
    SEELE_ASSERT(self < MAX_HARTS, "ktest::catch_panic: invalid cpuid {}", self);
    SEELE_ASSERT(g_panic_traps[self] == nullptr,
                 "ktest::catch_panic: nested panic traps are not supported");

    const bool saved_sie = riscv::is_intr_on();
    const size_t saved_trace_depth = g_traces[self].depth;
    panic_trap trap{};
    trap.owner = sched::current();
    g_panic_traps[self] = &trap;

    if(ktest_setjmp(&trap.jmp) == 0) {
        fn(ctx);
        g_panic_traps[self] = nullptr;
        return false;
    }

    SEELE_ASSERT(Spinlock::held_depth() == 0,
                 "ktest::catch_panic: panicked while holding {} spinlock(s)",
                 Spinlock::held_depth());
    g_traces[self].depth = saved_trace_depth;
    riscv::intr_restore(saved_sie);
    out_msg = trap.msg;
    return true;
}

bool expect_panic_impl(void (*fn)(void*) noexcept,
                       void* ctx,
                       std::string_view expected_substr,
                       const char* expr_text,
                       std::source_location location) noexcept {
    FixedString<PANIC_MSG_CAPACITY> msg{};
    if(!catch_panic(fn, ctx, msg)) {
        g_context.fail_formatted(location,
                                 "expected panic containing '{}' in `{}`",
                                 expected_substr,
                                 expr_text != nullptr ? expr_text : "(null)");
        return false;
    }

    if(!expected_substr.empty() && msg.view().find(expected_substr) == std::string_view::npos) {
        g_context.fail_formatted(location,
                                 "panic message mismatch: expected substring '{}', got '{}'",
                                 expected_substr,
                                 msg.view());
        return false;
    }

    return true;
}

Context& current() noexcept {
    return g_context;
}

void Context::skip(std::string_view reason) noexcept {
    if(!m_skip_claimed.exchange(true, std::memory_order_acq_rel)) {
        const size_t n =
            reason.size() < SKIP_REASON_CAPACITY ? reason.size() : SKIP_REASON_CAPACITY;
        (void)m_skip_reason.assign(std::string_view{reason.data(), n});
        m_skipped.store(true, std::memory_order_release);
    }
    abort_case();
}

void Context::skip_formatted(std::string_view fmt, format_args args) noexcept {
    char buf[SKIP_REASON_CAPACITY]{};
    const size_t n = vformat_to(std::span<char>{buf}, fmt, args);
    skip(std::string_view{buf, n});
}

bool Context::barrier() noexcept {
    if(m_hart_count <= 1) {
        return !aborted();
    }
    if(aborted()) {
        return false;
    }

    const uint32_t generation = m_barrier_generation.load(std::memory_order_acquire);
    const size_t arrived = m_barrier_arrived.fetch_add(1, std::memory_order_acq_rel) + 1;
    if(arrived == m_hart_count) {
        m_barrier_arrived.store(0, std::memory_order_relaxed);
        m_barrier_generation.fetch_add(1, std::memory_order_release);
        return !aborted();
    }

    while(m_barrier_generation.load(std::memory_order_acquire) == generation) {
        if(aborted()) {
            return false;
        }
        if(m_deadline_ticks != 0 && riscv::csrr(riscv::registers::time) >= m_deadline_ticks) {
            fail_message("barrier timed out", std::source_location::current());
            abort_case();
            return false;
        }
    }
    return !aborted();
}

void Context::fail(const char* expr, std::source_location location) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    println("  [FAIL] {}:{} (hart {}): expected {}",
            console::file_basename(location.file_name()),
            location.line(),
            cpuid(),
            expr);
    print_active_traces_locked();
}

void Context::fail_with_note(const char* expr,
                             std::source_location location,
                             std::string_view note_fmt,
                             format_args note_args) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    detail::BufferSink sink{g_fail_buf};
    (void)format_to(sink,
                    "{}:{} (hart {}): expected {} (",
                    console::file_basename(location.file_name()),
                    location.line(),
                    cpuid(),
                    expr);
    (void)vformat_to(sink, note_fmt, note_args);
    sink.putc(')');
    println("  [FAIL] {}", sink.view());
    print_active_traces_locked();
}

void Context::fail_message(std::string_view message, std::source_location location) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    println("  [FAIL] {}:{} (hart {}): {}",
            console::file_basename(location.file_name()),
            location.line(),
            cpuid(),
            message);
    print_active_traces_locked();
}

void Context::fail_message_formatted(std::source_location location,
                                     std::string_view fmt,
                                     format_args args) noexcept {
    fail_vformatted(location, fmt, args);
}

void Context::fail_vformatted(std::source_location location,
                              std::string_view fmt,
                              format_args args) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    detail::BufferSink sink{g_fail_buf};
    (void)format_to(sink,
                    "{}:{} (hart {}): ",
                    console::file_basename(location.file_name()),
                    location.line(),
                    cpuid());
    (void)vformat_to(sink, fmt, args);
    println("  [FAIL] {}", sink.view());
    print_active_traces_locked();
}

void Context::fail_vformatted_with_note(std::source_location location,
                                        std::string_view note_fmt,
                                        format_args note_args,
                                        std::string_view fmt,
                                        format_args args) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    detail::BufferSink sink{g_fail_buf};
    (void)format_to(sink,
                    "{}:{} (hart {}): ",
                    console::file_basename(location.file_name()),
                    location.line(),
                    cpuid());
    (void)vformat_to(sink, fmt, args);
    sink.write(" (");
    (void)vformat_to(sink, note_fmt, note_args);
    sink.putc(')');
    println("  [FAIL] {}", sink.view());
    print_active_traces_locked();
}

void Context::fail_binary(const char* op,
                          const char* lhs_expr,
                          const char* rhs_expr,
                          format_args values,
                          std::source_location location) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    const format_arg& lhs_val = values[0];
    const format_arg& rhs_val = values[1];
    const format_arg line_args[] = {
        format_detail::make_arg(console::file_basename(location.file_name())),
        format_detail::make_arg(location.line()),
        format_detail::make_arg(cpuid()),
        format_detail::make_arg(lhs_expr),
        format_detail::make_arg(op),
        format_detail::make_arg(rhs_expr),
        lhs_val,
        rhs_val,
    };
    vprintln("  [FAIL] {}:{} (hart {}): expected {} {} {}, got ({}) vs ({})",
             format_args{line_args, 8});
    print_active_traces_locked();
}

void Context::fail_binary_with_note(const char* op,
                                    const char* lhs_expr,
                                    const char* rhs_expr,
                                    format_args values,
                                    std::source_location location,
                                    std::string_view note_fmt,
                                    format_args note_args) noexcept {
    m_failures.fetch_add(1, std::memory_order_acq_rel);
    LockGuard guard{g_fail_print_lock};
    detail::BufferSink sink{g_fail_buf};
    const format_arg& lhs_val = values[0];
    const format_arg& rhs_val = values[1];
    const format_arg line_args[] = {
        format_detail::make_arg(console::file_basename(location.file_name())),
        format_detail::make_arg(location.line()),
        format_detail::make_arg(cpuid()),
        format_detail::make_arg(lhs_expr),
        format_detail::make_arg(op),
        format_detail::make_arg(rhs_expr),
        lhs_val,
        rhs_val,
    };
    (void)vformat_to(sink,
                     "{}:{} (hart {}): expected {} {} {}, got ({}) vs ({}) (",
                     format_args{line_args, 8});
    (void)vformat_to(sink, note_fmt, note_args);
    sink.putc(')');
    println("  [FAIL] {}", sink.view());
    print_active_traces_locked();
}

[[noreturn]] void worker_entry() {
    riscv::intr_on();
    const uint64_t self = cpuid();
    SEELE_ASSERT(self > 0 && self < MAX_HARTS, "ktest: invalid worker cpuid {}", self);

    worker_slot& slot = g_workers[self];
    {
        LockGuard guard{slot.lock};
        slot.thread = sched::current();
    }
    g_workers_ready.fetch_add(1, std::memory_order_release);

    while(true) {
        {
            IntrGuard intr_guard{};
            sched::SleepTicket ticket{};
            {
                LockGuard guard{slot.lock};
                if(slot.run_requested) {
                    slot.run_requested = false;
                } else {
                    ticket = sched::prepare_sleep();
                }
            }
            if(ticket) {
                sched::sleep(std::move(ticket));
                continue;
            }
        }

        const resolved_case* const rc = g_active_case.load(std::memory_order_acquire);
        SEELE_ASSERT(rc != nullptr, "ktest: worker woke without active case");
        void* const fixture = g_shared_fixture.load(std::memory_order_relaxed);

        reset_hart_traces();
        if(g_context.barrier()) {
            run_case_body(*rc, fixture);
        }
        verify_hart_postconditions(rc->tc);

        g_workers_done.fetch_add(1, std::memory_order_release);
    }
}

[[noreturn]] void runner_entry() {
    riscv::intr_on();

    const run_options opts = parse_bootargs(platform::info().cmdline());
    if(!opts.verbose) {
        console::set_min_level(console::LOG_LEVEL_WARN);
    }

    const size_t online_harts = wait_for_workers();
    collect_and_sort_cases();

    if(opts.list_only) {
        print_case_listing(opts.filter);
        console::flush();
        dev::poweroff(0);
    }

    if(opts.filter.empty()) {
        println("[ktest] running {} registered case(s) across {} hart(s)",
                g_all_case_count,
                online_harts);
    } else {
        println("[ktest] running filter '{}' ({} registered) across {} hart(s)",
                opts.filter,
                g_all_case_count,
                online_harts);
    }

    const uint64_t suite_start_ticks = riscv::csrr(riscv::registers::time);

    size_t matched = 0;
    size_t passed = 0;
    size_t failed = 0;
    size_t skipped = 0;

    const test_case* failed_cases[MAX_RECORDED_FAILURES]{};
    size_t recorded_failures = 0;
    slow_entry slowest[TOP_SLOW_COUNT]{};
    size_t slow_count = 0;

    for(size_t i = 0; i < g_all_case_count; ++i) {
        resolved_case& rc = g_all_cases[i];
        const test_case& tc = rc.tc;
        if(!matches_filter(tc, opts.filter)) {
            continue;
        }
        ++matched;

        if(tc.disabled_reason != nullptr) {
            ++skipped;
            println("[ SKIP ] {}.{} ({})", tc.suite, tc.name, tc.disabled_reason);
            continue;
        }

        if(tc.kind == CaseKind::Smp && online_harts < tc.min_harts) {
            ++skipped;
            println("[ SKIP ] {}.{} (requires >= {} harts, have {})",
                    tc.suite,
                    tc.name,
                    tc.min_harts,
                    online_harts);
            continue;
        }

        if(tc.timeout_ms != 0) {
            println("[ RUN  ] {}.{} (timeout={} ms)", tc.suite, tc.name, tc.timeout_ms);
        } else {
            println("[ RUN  ] {}.{}", tc.suite, tc.name);
        }
        console::flush();

        const resource_snapshot before = take_resource_snapshot();
        const uint32_t timeout_ms = tc.timeout_ms != 0 ? tc.timeout_ms : DEFAULT_CASE_TIMEOUT_MS;
        const uint64_t start_ticks = riscv::csrr(riscv::registers::time);
        const uint64_t deadline_ticks = start_ticks + ms_to_ticks(timeout_ms);
        const bool is_smp = tc.kind == CaseKind::Smp;
        const size_t participants = is_smp ? online_harts : 1;

        g_context.reset(participants, deadline_ticks, is_smp);
        reset_hart_traces();

        if(is_smp && online_harts > 1) {
            smp_dispatch_state dispatch_state{
                .rc = &rc,
                .online_harts = online_harts,
                .deadline_ticks = deadline_ticks,
            };
            if(tc.fixture_host != nullptr) {
                tc.fixture_host(&dispatch_smp_all_harts, &dispatch_state);
            } else {
                dispatch_smp_all_harts(nullptr, &dispatch_state);
            }
        } else if(tc.fixture_host != nullptr) {
            tc.fixture_host(
                [](void* fixture, void* raw_rc) noexcept {
                    if(!g_context.aborted()) {
                        run_case_body(*static_cast<const resolved_case*>(raw_rc), fixture);
                    }
                },
                &rc);
        } else {
            run_case_body(rc, nullptr);
        }

        verify_hart_postconditions(tc);

        if(!g_context.failed() && !g_context.skipped()) {
            check_resource_leaks(before, tc);
        }

        const uint64_t elapsed_ms = ticks_to_ms(riscv::csrr(riscv::registers::time) - start_ticks);

        if(g_context.failed()) {
            ++failed;
            if(recorded_failures < MAX_RECORDED_FAILURES) {
                failed_cases[recorded_failures++] = &tc;
            }
            record_slow_case(slowest, slow_count, &tc, elapsed_ms);
            println("[ FAIL ] {}.{} ({} ms)", tc.suite, tc.name, elapsed_ms);
            if(opts.fail_fast) {
                break;
            }
        } else if(g_context.skipped()) {
            ++skipped;
            const std::string_view reason = g_context.skip_reason();
            if(reason.empty()) {
                println("[ SKIP ] {}.{}", tc.suite, tc.name);
            } else {
                println("[ SKIP ] {}.{} ({})", tc.suite, tc.name, reason);
            }
        } else {
            ++passed;
            record_slow_case(slowest, slow_count, &tc, elapsed_ms);
            println("[ PASS ] {}.{} ({} ms)", tc.suite, tc.name, elapsed_ms);
        }
    }

    if(matched == 0) {
        println("[ktest] error: no test cases matched filter '{}'", opts.filter);
        console::flush();
        dev::poweroff(1);
    }

    const uint64_t total_ms = ticks_to_ms(riscv::csrr(riscv::registers::time) - suite_start_ticks);
    println("[ktest] summary: {} passed, {} failed, {} skipped ({} total, {} ms)",
            passed,
            failed,
            skipped,
            matched,
            total_ms);

    if(failed > 0) {
        println("[ktest] failed cases:");
        for(size_t i = 0; i < recorded_failures; ++i) {
            println("  - {}.{}", failed_cases[i]->suite, failed_cases[i]->name);
        }
        if(failed > recorded_failures) {
            println("  ... and {} more", failed - recorded_failures);
        }
    }

    if(matched > 1 && slow_count > 0) {
        println("[ktest] slowest cases:");
        for(size_t i = 0; i < slow_count; ++i) {
            println("  {:>5} ms  {}.{}",
                    slowest[i].elapsed_ms,
                    slowest[i].tc->suite,
                    slowest[i].tc->name);
        }
    }

    console::flush();
    dev::poweroff(failed == 0 ? 0 : 1);
}

namespace {

enum class SampleColor : uint8_t {
    Red = 1,
    Blue = 2,
};

struct SamplePoint {
    int32_t x = 0;
    int32_t y = 0;
};

struct[[= ktest::suite{"ktest"}]] KTestSuite {
    std::atomic<uint32_t> setup_calls{0};
    std::atomic<uint32_t> phase1_arrived{0};
    std::atomic<uint64_t> hart_sum{0};
    std::atomic<uintptr_t> shared_addr{0};
    std::atomic<uint32_t> abort_workers_entering{0};
    Context local_ctx{};

    void set_up() noexcept {
        setup_calls.fetch_add(1, std::memory_order_acq_rel);
    }

    void tear_down() noexcept {
        KTEST_EXPECT_EQ(setup_calls.load(std::memory_order_acquire), 1u);
    }

    [[= ktest::test]] void panic_catch() {
        FixedString<PANIC_MSG_CAPACITY> msg{};
        const bool caught = catch_panic([](void*) noexcept {}, nullptr, msg);
        KTEST_EXPECT(!caught);

        KTEST_EXPECT_PANIC(panic("direct panic msg"), "direct panic msg");
        KTEST_EXPECT_PANIC(SEELE_PANIC("formatted panic {}", 42), "formatted panic 42");
        KTEST_ASSERT_PANIC(SEELE_ASSERT(1 == 2, "assert detail {}", 7),
                           "assertion failed: 1 == 2: assert detail 7");
    }

    [[= ktest::test]] void assertions_and_value_formatting() {
        KTEST_SCOPED_TRACE("self-test phase {}", 1);

        KTEST_EXPECT_LT(-1, 1u, "mixed signed/unsigned LT");
        KTEST_EXPECT_LE(4, 4);
        KTEST_EXPECT_GT(10u, 2);
        KTEST_EXPECT_GE(5, 5, "GE check");
        KTEST_ASSERT_LT(1, 2);
        KTEST_ASSERT_LE(2, 2);
        KTEST_ASSERT_GT(3, 2);
        KTEST_ASSERT_GE(3, 3);

        const Result<int> ok_val{42};
        const Result<int> err_val = std::unexpected(uapi::err::NOENT);
        const Result<void> ok_void{};
        const std::optional<int> some_opt{99};
        const std::optional<int> none_opt = std::nullopt;

        KTEST_EXPECT_OK(ok_val);
        KTEST_ASSERT_OK(ok_void, "void expected");
        KTEST_EXPECT_OK(some_opt);
        KTEST_ASSERT_OK(some_opt);
        KTEST_EXPECT_ERR(err_val, uapi::err::NOENT);
        KTEST_ASSERT_ERR(err_val, uapi::err::NOENT, "err check");

        KTEST_ASSERT_OK_INTO(const int unwrapped_res, ok_val);
        KTEST_EXPECT_EQ(unwrapped_res, 42);
        KTEST_ASSERT_OK_INTO(const int unwrapped_opt, some_opt, "unwrap some_opt={}", 99);
        KTEST_EXPECT_EQ(unwrapped_opt, 99);

        bool no_fail_helper_ran = false;
        auto ok_helper = [&]() noexcept {
            KTEST_EXPECT_EQ(unwrapped_res, 42);
            no_fail_helper_ran = true;
        };
        KTEST_ASSERT_NO_FAIL(ok_helper());
        KTEST_EXPECT(no_fail_helper_ran);
        KTEST_EXPECT_EQ(ktest::current().failure_count(), 0u);

        constexpr std::array<std::byte, 4> bytes_a{std::byte{0xde},
                                                   std::byte{0xad},
                                                   std::byte{0xbe},
                                                   std::byte{0xef}};
        constexpr std::array<std::byte, 4> bytes_b{std::byte{0xde},
                                                   std::byte{0xad},
                                                   std::byte{0xbe},
                                                   std::byte{0xef}};
        KTEST_EXPECT_BYTES_EQ(bytes_a, bytes_b);
        KTEST_ASSERT_BYTES_EQ(bytes_a, bytes_b, "identical byte arrays");

        auto fmt_one = [](const auto& v, std::span<char> out) noexcept -> std::string_view {
            const size_t n = format_to(out, "{}", ValueFormat{v});
            return std::string_view{out.data(), n};
        };

        char buf[128]{};
        const SamplePoint pt{.x = 3, .y = -5};
        KTEST_EXPECT_EQ(fmt_one(pt, buf), std::string_view{"SamplePoint{x=3, y=-5}"});
        KTEST_EXPECT_EQ(fmt_one(SampleColor::Blue, buf), std::string_view{"Blue (2)"});
        KTEST_EXPECT_EQ(fmt_one(nullptr, buf), std::string_view{"nullptr"});
        KTEST_EXPECT_EQ(fmt_one(static_cast<const int*>(nullptr), buf),
                        std::string_view{"nullptr"});
        KTEST_EXPECT_EQ(fmt_one(err_val, buf), std::string_view{"Err(NOENT (-2))"});
        KTEST_EXPECT_EQ(fmt_one(none_opt, buf), std::string_view{"nullopt"});
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_shared_fixture_and_barrier() {
        const size_t participants = ktest::hart_count();
        KTEST_ASSERT_GE(participants, size_t{2});
        KTEST_EXPECT_EQ(setup_calls.load(std::memory_order_acquire), 1u);

        const uintptr_t my_addr = reinterpret_cast<uintptr_t>(this);
        if(cpuid() == 0) {
            shared_addr.store(my_addr, std::memory_order_release);
        }
        KTEST_BARRIER();

        KTEST_EXPECT_EQ(my_addr, shared_addr.load(std::memory_order_acquire));
        phase1_arrived.fetch_add(1, std::memory_order_acq_rel);
        hart_sum.fetch_add(cpuid() + 1, std::memory_order_acq_rel);
        KTEST_BARRIER();

        const uint64_t expected_sum =
            (static_cast<uint64_t>(participants) * (participants + 1)) / 2;
        KTEST_EXPECT_EQ(phase1_arrived.load(std::memory_order_acquire),
                        static_cast<uint32_t>(participants));
        KTEST_EXPECT_EQ(hart_sum.load(std::memory_order_acquire), expected_sum);
        KTEST_BARRIER();
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_barrier_abort_no_deadlock() {
        const size_t participants = ktest::hart_count();
        KTEST_ASSERT_GE(participants, size_t{2});

        if(cpuid() == 0) {
            const uint64_t deadline = riscv::csrr(riscv::registers::time) + ms_to_ticks(5000);
            local_ctx.reset(participants, deadline, true);
        }
        KTEST_BARRIER();

        if(cpuid() == 0) {
            while(abort_workers_entering.load(std::memory_order_acquire) < participants - 1) {}
            local_ctx.abort_case();
        } else {
            abort_workers_entering.fetch_add(1, std::memory_order_acq_rel);
            const bool arrived = local_ctx.barrier();
            KTEST_EXPECT(!arrived);
            KTEST_EXPECT(local_ctx.aborted());
        }

        KTEST_BARRIER();
    }

    [[= ktest::test]] void resource_counters_stable() {
        const resource_snapshot s0 = take_resource_snapshot();

        {
            phymem::UniquePage page = phymem::alloc();
            KTEST_ASSERT(static_cast<bool>(page));
            KTEST_EXPECT_EQ(phymem::free_pages() + 1, s0.free_pages);
        }
        KTEST_EXPECT_EQ(phymem::free_pages(), s0.free_pages);

        {
            void* const obj = heap::alloc(64);
            KTEST_ASSERT_NE(obj, nullptr);
            const heap::heap_stats mid = heap::stats();
            KTEST_EXPECT_EQ(mid.live_objects, s0.heap.live_objects + 1);
            heap::free(obj);
        }
        {
            const resource_snapshot s1 = take_resource_snapshot();
            KTEST_EXPECT_EQ(s1.heap.live_objects, s0.heap.live_objects);
            const leak_deltas d = compute_leak_deltas(s0, s1);
            KTEST_EXPECT_EQ(d.phys_pages, int64_t{0});
        }

        {
            vm::k::UniqueStack stack = vm::k::alloc_stack();
            KTEST_ASSERT(static_cast<bool>(stack));
            const vm::k::runtime_stats mid = vm::k::stats();
            KTEST_EXPECT_EQ(mid.live_kstacks, s0.vm.live_kstacks + 1);
        }
        {
            const resource_snapshot s2 = take_resource_snapshot();
            KTEST_EXPECT_EQ(s2.vm.live_kstacks, s0.vm.live_kstacks);
            const leak_deltas d = compute_leak_deltas(s0, s2);
            KTEST_EXPECT_EQ(d.phys_pages, int64_t{0});
            KTEST_EXPECT_EQ(d.heap_objects, int64_t{0});
            KTEST_EXPECT_EQ(d.kstacks, int64_t{0});
        }
    }
};

KTEST_SUITE(KTestSuite);

}  // namespace

}  // namespace ktest
