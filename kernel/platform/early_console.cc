// Early boot console (platform/early_console.h).
//
// Self-contained output sink for the pre-driver boot stage backed by the
// OpenSBI Debug Console (DBCN) extension.

#include "platform/early_console.h"

#include <cstdint>
#include <string_view>

#include "arch/sbi/sbi.h"
#include "diag/console.h"
#include "diag/console_sink.h"

namespace platform {
namespace {

class SbiDebugConsoleSink final : public console::Sink {
public:
    constexpr SbiDebugConsoleSink() noexcept = default;

    void write_sync(std::string_view data) noexcept override {
        write_emergency(data);
    }

    void flush() noexcept override {}

    void write_emergency(std::string_view data) noexcept override {
        for(char c: data) {
            (void)sbi::dbcn::write_byte(static_cast<uint8_t>(c));
        }
    }

    void enter_panic() noexcept override {}
};

constinit SbiDebugConsoleSink g_sbi_console;

}  // namespace

bool attach_early_console() noexcept {
    if(!sbi::base::probe_extension(sbi::eid::DBCN)) {
        return false;
    }
    console::attach_boot(g_sbi_console);
    return true;
}

}  // namespace platform
