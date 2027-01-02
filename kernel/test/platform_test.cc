#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <string.h>

#include "linker.h"
#include "arch/hart.h"
#include "arch/riscv.h"
#include "arch/sbi/sbi.h"
#include "arch/timer.h"
#include "arch/trap.h"
#include "boot/stack.h"
#include "dev/char_registry.h"
#include "dev/power.h"
#include "diag/console.h"
#include "diag/console_sink.h"
#include "io/char_device.h"
#include "mm/addr.h"
#include "mm/vm.h"
#include "platform/device.h"
#include "platform/platform.h"
#include "proc/thread.h"
#include "sched/schedule.h"
#include "test/ktest.h"
#include "uapi/syscall.h"
#include "util/interface.h"

namespace {

struct[[= ktest::suite{"platform"}]] PlatformSuite {
    [[= ktest::test]] static void boot_topology_and_drivers() {
        const platform::Info& info = platform::info();
        KTEST_EXPECT(!info.memory().usable().empty());
        KTEST_EXPECT(!info.memory().reserved().empty());
        const auto no_map = info.memory().no_map();
        KTEST_EXPECT(!no_map.empty());
        for(size_t i = 0; i < no_map.size(); ++i) {
            if(i > 0) {
                const Paddr prev_end = range_end(no_map[i - 1].base, no_map[i - 1].size);
                KTEST_EXPECT_LT(prev_end, no_map[i].base);
            }
            if(no_map[i].size != 0 && no_map[i].base < vm::k::DIRECT_MAP_END) {
                const uint64_t size = (no_map[i].size > vm::k::DIRECT_MAP_END - no_map[i].base)
                                          ? (vm::k::DIRECT_MAP_END - no_map[i].base)
                                          : no_map[i].size;
                const phys_range cover = page_aligned_cover(no_map[i].base, size);
                KTEST_EXPECT(!vm::k::translate(vm::k::p2v(cover.base), 0).has_value());
                KTEST_EXPECT(
                    !vm::k::translate(vm::k::p2v(cover.base + (cover.size - riscv::PGSIZE)), 0)
                         .has_value());
            }
        }
        KTEST_EXPECT(!info.harts().empty());
        KTEST_EXPECT_LE(info.harts().size(), boot::STACK_COUNT);
        KTEST_EXPECT_LE(boot::pool_size(info.harts().size()), linker::BOOT_STACK.size());
        KTEST_EXPECT_GT(info.timebase_frequency(), uint64_t{0});
        KTEST_EXPECT_EQ(timer::frequency(), info.timebase_frequency());
        KTEST_EXPECT_EQ(timer::using_sstc(), info.has_sstc());
        KTEST_EXPECT(console::attached());
        KTEST_EXPECT_NE(dev::active_char(), nullptr);
        KTEST_EXPECT(dev::can_poweroff());

        bool found_irq_controller = false;
        bool found_console_sink = false;
        bool found_char_device = false;
        bool found_power_device = false;

        for(const platform::Device& item: info.devices()) {
            if(item.status() != platform::Device::Status::Bound || item.object() == nullptr) {
                continue;
            }
            if(interface_cast<trap::ExternalController>(item.object()) != nullptr) {
                found_irq_controller = true;
                KTEST_EXPECT_EQ(interface_cast<dev::PowerDevice>(item.object()), nullptr);
            }
            if(interface_cast<console::Sink>(item.object()) != nullptr) {
                found_console_sink = true;
            }
            if(interface_cast<io::CharDevice>(item.object()) != nullptr) {
                found_char_device = true;
            }
            if(interface_cast<dev::PowerDevice>(item.object()) != nullptr) {
                found_power_device = true;
                KTEST_EXPECT_EQ(interface_cast<console::Sink>(item.object()), nullptr);
                KTEST_EXPECT_EQ(interface_cast<io::CharDevice>(item.object()), nullptr);
            }
        }

        KTEST_EXPECT(found_irq_controller);
        KTEST_EXPECT(found_console_sink);
        KTEST_EXPECT(found_char_device);
        KTEST_EXPECT(found_power_device);
    }

    [[= ktest::test]] static void sbi_interface() {
        const sbi::version ver = sbi::base::spec_version();
        KTEST_EXPECT(ver.major > 0 || ver.minor >= 2);
        KTEST_EXPECT(sbi::base::probe_extension(sbi::eid::BASE));
        KTEST_EXPECT(sbi::base::probe_extension(sbi::eid::HSM));
        KTEST_EXPECT(sbi::base::probe_extension(sbi::eid::TIME));
        KTEST_EXPECT(sbi::base::probe_extension(sbi::eid::SRST));
        KTEST_EXPECT(sbi::base::probe_extension(sbi::eid::DBCN));
        KTEST_EXPECT(sbi::base::probe_extension(sbi::eid::FWFT));
        KTEST_EXPECT(!sbi::base::probe_extension(0xdeadbeefull));

        const sbi::Result<uint64_t> adue = sbi::fwft::get(sbi::FwftFeature::PteAdHwUpdating);
        KTEST_ASSERT_OK(adue);
        KTEST_EXPECT_EQ(*adue, uint64_t{1});
    }

    [[= ktest::test]] static void char_device_blocking_write() {
        io::CharDevice* const chr = dev::active_char();
        KTEST_ASSERT_NE(chr, nullptr);

        // Exceed Ns16550's 128-byte TX ring so this exercises the WaitQueue sleep
        // and UART TX-empty IRQ wakeup path end to end.
        constexpr size_t PAYLOAD_SIZE = 320;
        char payload[PAYLOAD_SIZE]{};
        memset(payload, '.', PAYLOAD_SIZE - 1);
        memcpy(payload, "[ktest-char] ", 13);
        payload[PAYLOAD_SIZE - 1] = '\n';

        const auto res = chr->write(std::span<const char>{payload, PAYLOAD_SIZE});
        KTEST_ASSERT_OK(res);
        KTEST_EXPECT_EQ(*res, PAYLOAD_SIZE);
    }

    [[= ktest::smp]] static void smp_log_and_char_write() {
        io::CharDevice* const chr = dev::active_char();
        KTEST_ASSERT_NE(chr, nullptr);

        KTEST_BARRIER();

        if(cpuid() == 0) {
            constexpr size_t PAYLOAD_SIZE = 256;
            char payload[PAYLOAD_SIZE]{};
            memset(payload, '-', PAYLOAD_SIZE - 1);
            memcpy(payload, "[ktest-smp-char] ", 17);
            payload[PAYLOAD_SIZE - 1] = '\n';

            for(int round = 0; round < 3; ++round) {
                const auto res = chr->write(std::span<const char>{payload, PAYLOAD_SIZE});
                KTEST_ASSERT_OK(res);
                KTEST_EXPECT_EQ(*res, PAYLOAD_SIZE);
            }
        } else {
            // Concurrent synchronous kernel logs drain Ns16550's async TX ring
            // under console::g_lock -> m_lock while keeping IER_TX_EMPTY armed for
            // any blocked writer on hart 0.
            for(int round = 0; round < 3; ++round) {
                LOG_DEBUG("ktest: smp sync log hart {} round {}", cpuid(), round);
            }
        }

        KTEST_BARRIER();
    }

    [[= ktest::smp]] static void smp_char_device_concurrent_write() {
        io::CharDevice* const chr = dev::active_char();
        KTEST_ASSERT_NE(chr, nullptr);

        // Exceed Ns16550's 128-byte TX ring from every hart concurrently so
        // `m_tx_writer` (Mutex) serializes multi-chunk writers across harts.
        constexpr size_t PAYLOAD_SIZE = 160;
        char payload[PAYLOAD_SIZE]{};
        const char fill = static_cast<char>('0' + (cpuid() % 10));
        memset(payload, fill, PAYLOAD_SIZE - 1);
        memcpy(payload, "[ktest-mtx-tx] ", 15);
        payload[PAYLOAD_SIZE - 1] = '\n';

        KTEST_BARRIER();
        {
            const auto res = chr->write(std::span<const char>{payload, PAYLOAD_SIZE});
            KTEST_ASSERT_OK(res);
            KTEST_EXPECT_EQ(*res, PAYLOAD_SIZE);
        }
        KTEST_BARRIER();
    }

    [[= ktest::test]] static void libc_string_primitives() {
        char buf[32]{};
        memset(buf, 'x', 16);
        KTEST_EXPECT_EQ(memcmp(buf, "xxxxxxxxxxxxxxxx", 16), 0);

        memcpy(buf, "0123456789abcdef", 17);
        KTEST_EXPECT_EQ(strlen(buf), size_t{16});
        KTEST_EXPECT_EQ(strcmp(buf, "0123456789abcdef"), 0);
        KTEST_EXPECT_EQ(strncmp(buf, "012345999", 6), 0);
        KTEST_EXPECT_LT(strncmp(buf, "012345999", 7), 0);

        // Overlapping forward and backward memmove.
        memmove(buf + 2, buf, 10);
        KTEST_EXPECT_EQ(memcmp(buf, "010123456789cdef", 16), 0);
        memmove(buf, buf + 2, 10);
        KTEST_EXPECT_EQ(memcmp(buf, "012345678989cdef", 16), 0);

        KTEST_EXPECT_EQ(memchr(buf, '7', 16), static_cast<void*>(buf + 7));
        KTEST_EXPECT_EQ(memchr(buf, 'z', 16), nullptr);
    }

    [[= ktest::test]] static void char_device_read_interrupt_fast_path() {
        if(cpuid() != 0) {
            return;
        }
        io::CharDevice* const chr = dev::active_char();
        KTEST_ASSERT_NE(chr, nullptr);

        proc::Thread* const self = sched::current();
        KTEST_ASSERT_NE(self, nullptr);
        self->set_interrupt_flag(proc::INTERRUPT_SIGNAL);

        char rx[8]{};
        const auto res = chr->read(std::span<char>{rx, sizeof(rx)});
        self->clear_interrupt_flags(proc::INTERRUPT_SIGNAL);

        KTEST_EXPECT_ERR(res, uapi::err::INTR);
    }

    [[= ktest::test]] static void console_helpers() {
        using console::Level;

        // Active threshold matches the configured MIN_LOG_LEVEL.
        static_assert(console::level_enabled(Level::Debug) ==
                      (console::MIN_LOG_LEVEL <= console::LOG_LEVEL_DEBUG));
        static_assert(console::level_enabled(Level::Err) ==
                      (console::MIN_LOG_LEVEL <= console::LOG_LEVEL_ERR));

        // DEBUG threshold enables every severity.
        static_assert(console::level_enabled(Level::Debug, console::LOG_LEVEL_DEBUG));
        static_assert(console::level_enabled(Level::Info, console::LOG_LEVEL_DEBUG));
        static_assert(console::level_enabled(Level::Warn, console::LOG_LEVEL_DEBUG));
        static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_DEBUG));

        // INFO threshold drops Debug only.
        static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_INFO));
        static_assert(console::level_enabled(Level::Info, console::LOG_LEVEL_INFO));
        static_assert(console::level_enabled(Level::Warn, console::LOG_LEVEL_INFO));
        static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_INFO));

        // WARN threshold keeps Warn and Err.
        static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_WARN));
        static_assert(!console::level_enabled(Level::Info, console::LOG_LEVEL_WARN));
        static_assert(console::level_enabled(Level::Warn, console::LOG_LEVEL_WARN));
        static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_WARN));

        // ERROR threshold keeps Err only.
        static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_ERR));
        static_assert(!console::level_enabled(Level::Info, console::LOG_LEVEL_ERR));
        static_assert(!console::level_enabled(Level::Warn, console::LOG_LEVEL_ERR));
        static_assert(console::level_enabled(Level::Err, console::LOG_LEVEL_ERR));

        // OFF disables every log level.
        static_assert(!console::level_enabled(Level::Debug, console::LOG_LEVEL_OFF));
        static_assert(!console::level_enabled(Level::Info, console::LOG_LEVEL_OFF));
        static_assert(!console::level_enabled(Level::Warn, console::LOG_LEVEL_OFF));
        static_assert(!console::level_enabled(Level::Err, console::LOG_LEVEL_OFF));

        KTEST_EXPECT(console::level_enabled(Level::Info, console::LOG_LEVEL_INFO));
        KTEST_EXPECT(!console::level_enabled(Level::Debug, console::LOG_LEVEL_INFO));
        KTEST_EXPECT(!console::level_enabled(Level::Err, console::LOG_LEVEL_OFF));

        KTEST_EXPECT_EQ(console::file_basename("src/kernel/mm/vm.cc"), std::string_view{"vm.cc"});
        KTEST_EXPECT_EQ(console::file_basename("vm.cc"), std::string_view{"vm.cc"});
        KTEST_EXPECT_EQ(console::file_basename("dir/"), std::string_view{""});
    }
};

KTEST_SUITE(PlatformSuite);

}  // namespace
