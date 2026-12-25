// Multi-threaded user-mode demo exercising `thread_create`, `getpid`, `gettid`,
// `yield`, and per-thread `thread_exit`.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "crt/io.h"
#include "crt/syscall.h"

namespace {

constexpr size_t WORKER_COUNT = 3;
constexpr uint32_t TICKS_PER_WORKER = 5;
constexpr size_t WORKER_STACK_SIZE = 4096;

static_assert(std::atomic<uint32_t>::is_always_lock_free,
              "user atomics must not require libatomic helpers");

alignas(16) std::byte g_worker_stacks[WORKER_COUNT][WORKER_STACK_SIZE]{};
std::atomic<uint32_t> g_ticks{0};
std::atomic<uint32_t> g_done{0};

void worker_entry(uint64_t index) noexcept {
    const uint64_t pid = user::sys::getpid();
    const uint64_t tid = user::sys::gettid();
    user::println("[mtdemo] worker {} started (pid={} tid={})", index, pid, tid);

    for(uint32_t i = 0; i < TICKS_PER_WORKER; ++i) {
        g_ticks.fetch_add(1, std::memory_order_relaxed);
        user::sys::yield();
    }

    user::println("[mtdemo] worker {} exiting (tid={})", index, tid);
    g_done.fetch_add(1, std::memory_order_release);
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    const uint64_t pid = user::sys::getpid();
    const uint64_t main_tid = user::sys::gettid();
    user::println("[mtdemo] main started (pid={} tid={})", pid, main_tid);

    for(size_t i = 0; i < WORKER_COUNT; ++i) {
        void* const stack_top = g_worker_stacks[i] + WORKER_STACK_SIZE;
        const int64_t tid = user::sys::thread_create(&worker_entry, stack_top, i);
        if(tid < 0) {
            user::println("[mtdemo] thread_create({}) failed (err={})", i, tid);
            return 1;
        }
    }

    while(g_done.load(std::memory_order_acquire) < WORKER_COUNT) {
        user::sys::yield();
    }

    const uint32_t total = g_ticks.load(std::memory_order_relaxed);
    const uint32_t expected = static_cast<uint32_t>(WORKER_COUNT * TICKS_PER_WORKER);
    user::println("[mtdemo] all {} workers finished (ticks={}/{})", WORKER_COUNT, total, expected);
    return total == expected ? 0 : 1;
}
