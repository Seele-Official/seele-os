// Early boot SBI fallbacks (platform/early.h).
//
// Self-contained console sink and power backend for the pre-driver boot stage,
// backed by OpenSBI DBCN and SRST.

#include "platform/early.h"

#include <cstdint>
#include <string_view>

#include "arch/sbi/sbi.h"
#include "dev/power.h"
#include "diag/console.h"
#include "diag/console_sink.h"

namespace platform::early {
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

class SbiPower final : public dev::PowerDevice {
public:
    constexpr SbiPower() noexcept = default;

    void poweroff(uint16_t code) noexcept override {
        const sbi::ResetReason reason =
            code == 0 ? sbi::ResetReason::NoReason : sbi::ResetReason::SystemFailure;
        (void)sbi::srst::system_reset(sbi::ResetType::Shutdown, reason);
    }
};

constinit SbiDebugConsoleSink g_sbi_console;
constinit SbiPower g_sbi_power;

}  // namespace

status init() noexcept {
    status attached{};
    if(sbi::base::probe_extension(sbi::eid::DBCN)) {
        console::attach_boot(g_sbi_console);
        attached.console = true;
    }
    if(sbi::base::probe_extension(sbi::eid::SRST)) {
        dev::attach(g_sbi_power);
        attached.power = true;
    }
    return attached;
}

}  // namespace platform::early
