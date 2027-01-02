#include "diag/console.h"

#include <atomic>
#include <cstddef>
#include <optional>
#include <source_location>
#include <string_view>

#include "concurrency/spinlock.h"
#include "util/format.h"
#include "util/lock_guard.h"

namespace {

// Active synchronous output sink (early console or full driver). Normal output
// and flush serialize under `g_lock`; emergency output bypasses `g_lock`
// completely and calls console::Sink::write_emergency().
std::atomic<console::Sink*> g_sink{nullptr};
Spinlock g_lock{};

// Latched by console::enter_panic() and never cleared. Once set, normal output
// and flush calls return without taking `g_lock` so surviving harts do not
// clutter or contend with the panicking hart's emergency output.
std::atomic<bool> g_panicking{false};

// Runtime minimum log level threshold checked in `console::vlog()`. Clamped to
// `[console::MIN_LOG_LEVEL, console::LOG_LEVEL_OFF]`.
std::atomic<uint8_t> g_runtime_min_level{console::MIN_LOG_LEVEL};

// One staging chunk. Output is formatted into this buffer and handed to the
// sink in one call; the console lock is held across the whole line, so a line
// longer than the chunk stays contiguous. 64 bytes keeps the staging buffer
// cheap enough to live on any kernel stack, including the interrupt stack
// shared with trap handling.
constexpr size_t WRITE_CHUNK = 64;

// The formatted-byte sink for one vprint()/println() or emergency call.
//
// `write_sync`/`write_emergency` are the two sink paths; `m_is_emergency` is
// fixed at construction so a panic starting on another hart cannot switch this
// call mid-line between locked and lock-free paths. The destructor submits the
// last partial chunk.
class Writer final : public FormatSink {
public:
    explicit Writer(bool is_emergency) noexcept : m_is_emergency(is_emergency) {}

    ~Writer() noexcept {
        flush();
    }

    void write(std::string_view text) noexcept override {
        for(char c: text) {
            m_stage[m_count++] = c;
            if(m_count == WRITE_CHUNK) {
                flush();
            }
        }
    }

    void flush() noexcept {
        if(m_count == 0) {
            return;
        }
        if(console::Sink* sink = g_sink.load(std::memory_order_acquire); sink != nullptr) {
            const std::string_view chunk{m_stage, m_count};
            if(m_is_emergency) {
                sink->write_emergency(chunk);
            } else {
                sink->write_sync(chunk);
            }
        }
        m_count = 0;
    }

private:
    char m_stage[WRITE_CHUNK]{};
    size_t m_count = 0;
    bool m_is_emergency = false;
};

// What a log line adds to its message: the level tag and the position the call
// came from. The two are always known or absent together, so they travel as one
// value; print() and println() pass an empty optional and get no prefix. The
// struct holds nothing but an enum and a source_location, so the optional stays
// trivially copyable and never touches a heap.
struct log_line {
    console::Level level;
    std::source_location source;
};

// Format one message into `out`, optionally prepending the log prefix and
// appending a trailing newline.
//
// `out` is the already-chosen output path: the caller either holds the console
// lock (normal sync write) or is on the lock-free emergency panic path.
void vprint_common(std::string_view fmt,
                   format_args args,
                   bool newline,
                   std::optional<log_line> line,
                   Writer& out) noexcept {
    if(line.has_value()) {
        if(line->source.line() != 0) {
            format_to(out,
                      "{}{}:{}: ",
                      line->level,
                      console::file_basename(line->source.file_name()),
                      line->source.line());
        } else {
            format_to(out, "{}", line->level);
        }
    }

    vformat_to(out, fmt, args);

    if(newline) {
        out.putc('\n');
    }
}

// Normal synchronous output path: drops lines once panic mode is latched;
// otherwise holds `g_lock` for the duration of the call.
void vprint_impl(std::string_view fmt,
                 format_args args,
                 bool newline,
                 std::optional<log_line> line) noexcept {
    if(g_panicking.load(std::memory_order_acquire)) {
        return;
    }
    LockGuard guard{g_lock};
    Writer out{false};
    vprint_common(fmt, args, newline, line, out);
}

}  // namespace

namespace console {

void attach(Sink& sink) noexcept {
    LockGuard guard{g_lock};
    Sink* const previous = g_sink.load(std::memory_order_relaxed);
    if(previous != nullptr && previous != &sink) {
        // Finish any in-flight output from the previous sink before handing
        // over so early-console-to-driver transition does not corrupt or
        // reorder output.
        previous->flush();
    }
    g_sink.store(&sink, std::memory_order_release);
}

void attach_boot(Sink& sink) noexcept {
    // Lockless: runs on the boot hart before other harts, interrupts, or
    // spinlock misuse paths are ready.
    g_sink.store(&sink, std::memory_order_release);
}

bool attached() noexcept {
    return g_sink.load(std::memory_order_acquire) != nullptr;
}

void flush() noexcept {
    if(g_panicking.load(std::memory_order_acquire)) {
        return;
    }
    LockGuard guard{g_lock};
    if(Sink* sink = g_sink.load(std::memory_order_acquire); sink != nullptr) {
        sink->flush();
    }
}

void enter_panic() noexcept {
    g_panicking.store(true, std::memory_order_release);
    if(Sink* sink = g_sink.load(std::memory_order_acquire); sink != nullptr) {
        sink->enter_panic();
    }
}

void vprint_emergency(std::string_view fmt, format_args args) noexcept {
    Writer out{true};
    vprint_common(fmt, args, false, std::nullopt, out);
}

void vprintln_emergency(std::string_view fmt, format_args args) noexcept {
    Writer out{true};
    vprint_common(fmt, args, true, std::nullopt, out);
}

void set_min_level(uint8_t level) noexcept {
    if(level < MIN_LOG_LEVEL) {
        level = MIN_LOG_LEVEL;
    } else if(level > LOG_LEVEL_OFF) {
        level = LOG_LEVEL_OFF;
    }
    g_runtime_min_level.store(level, std::memory_order_relaxed);
}

uint8_t min_level() noexcept {
    return g_runtime_min_level.load(std::memory_order_relaxed);
}

void vlog(Level level,
          std::source_location source,
          std::string_view fmt,
          format_args args) noexcept {
    if(!level_enabled(level) ||
       static_cast<uint8_t>(level) < g_runtime_min_level.load(std::memory_order_relaxed)) {
        return;
    }
    vprint_impl(fmt, args, true, log_line{level, source});
}

}  // namespace console

void vprint(std::string_view fmt, format_args args) noexcept {
    vprint_impl(fmt, args, false, std::nullopt);
}

void vprintln(std::string_view fmt, format_args args) noexcept {
    vprint_impl(fmt, args, true, std::nullopt);
}
