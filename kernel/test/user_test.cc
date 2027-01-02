#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <string.h>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "concurrency/intr_guard.h"
#include "concurrency/semaphore.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "proc/elf_format.h"
#include "proc/elf_loader.h"
#include "proc/exec.h"
#include "proc/fd_table.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"
#include "test/ktest.h"
#include "test/rv_asm.h"
#include "test/test_wait.h"
#include "uapi/syscall.h"
#include "util/format.h"
#include "util/path.h"
#include "util/unique_ptr.h"

namespace {

using namespace ktest::rv;

constexpr Vaddr TEST_CODE_VA = vm::u::BASE + 0x10000;
constexpr Vaddr TEST_DATA_VA = vm::u::BASE + 0x20000;
constexpr Vaddr TEST_STACK_PAGE_VA = vm::u::STACK_TOP - riscv::PGSIZE;

// Build a minimal U-mode process page table containing a code page at
// `TEST_CODE_VA` and a 1-page stack at `TEST_STACK_PAGE_VA`.
[[nodiscard]] vm::UniquePageTable
    make_simple_user_pagetable(std::span<const uint32_t> code) noexcept {
    vm::UniquePageTable pt = vm::create_process_pagetable();
    phymem::UniquePage code_pa = phymem::alloc();
    phymem::UniquePage stack_pa = phymem::alloc();
    if(!pt || !code_pa || !stack_pa) {
        return {};
    }

    auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
    memset(code_dst, 0, riscv::PGSIZE);
    memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);
    memcpy(code_dst, code.data(), code.size_bytes());

    if(!vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X) ||
       !vm::u::map(pt.get(),
                   TEST_STACK_PAGE_VA,
                   std::move(stack_pa),
                   riscv::PTE_R | riscv::PTE_W)) {
        return {};
    }

    riscv::fence_i();
    return pt;
}

Semaphore g_kthread_ran{0};

void kthread_self_exit_fn() noexcept {
    g_kthread_ran.release();
}

struct[[= ktest::suite{"user"}]] UserSuite {
    proc::Pid smp_kill_waiter_pid = proc::KERNEL_PID;
    size_t smp_fs_spawn_baseline = 0;
    std::atomic<bool> smp_waiter_ready{false};

    [[= ktest::test]] static void fs_user_programs_load() {
        struct program_case {
            PathView path;
            std::string_view name;
        };

        constexpr program_case PROGRAMS[] = {
            {"/sbin/init",    "init"   },
            {"/bin/sh",       "sh"     },
            {"/bin/toolbox",  "toolbox"},
            {"/tests/mtdemo", "mtdemo" },
            {"/tests/spin",   "spin"   },
        };

        const size_t baseline_procs = proc::user_process_count();
        RefPtr<fs::Namespace> ns = fs::root_namespace();

        // 1. Pure ELF loader maps PT_LOAD segments (W^X) without mapping the user stack.
        for(const program_case& prog: PROGRAMS) {
            KTEST_ASSERT_OK_INTO(auto file, ns->open(prog.path, fs::OpenMode::Read));
            KTEST_ASSERT_OK_INTO(const elf::loaded_elf loaded, elf::load_user_elf(*file));
            const Paddr pt = loaded.pagetable.get();
            KTEST_EXPECT(range_contains(vm::u::BASE, vm::u::LOAD_LIMIT, loaded.entry));
            KTEST_EXPECT_OK(vm::u::translate(pt, loaded.entry, riscv::PTE_R | riscv::PTE_X));
            KTEST_EXPECT(!vm::u::translate(pt, loaded.entry, riscv::PTE_W).has_value());
            KTEST_EXPECT(!vm::u::translate(pt, vm::u::STACK_TOP - 8, riscv::PTE_R).has_value());
        }

        // 2. create_user_program maps the zeroed guarded RW/NX user stack with an
        //    empty FdTable (default INITIAL_USER_SP encodes {argc=0, nullptr}), and
        //    dropping an unstarted ProcessHandle cleanly reclaims it in on_zero_refs().
        for(const program_case& prog: PROGRAMS) {
            {
                KTEST_ASSERT_OK_INTO(proc::user_program created,
                                     proc::create_user_program(prog.path));
                KTEST_EXPECT_EQ(created.process->state(), proc::ProcessState::Created);
                KTEST_EXPECT_EQ(created.process->name(), prog.name);
                KTEST_EXPECT_EQ(created.process->fds().count(), size_t{0});

                const Paddr pt = created.process->pagetable();
                KTEST_EXPECT(range_contains(vm::u::BASE, vm::u::LOAD_LIMIT, created.entry));
                KTEST_EXPECT_OK(vm::u::translate(pt, created.entry, riscv::PTE_R | riscv::PTE_X));
                KTEST_EXPECT(!vm::u::translate(pt, created.entry, riscv::PTE_W).has_value());

                const Vaddr top_stack_byte = vm::u::STACK_TOP - 8;
                KTEST_EXPECT_OK(vm::u::translate(pt, top_stack_byte, riscv::PTE_R | riscv::PTE_W));
                KTEST_EXPECT(!vm::u::translate(pt, top_stack_byte, riscv::PTE_X).has_value());
                KTEST_EXPECT(!vm::u::translate(pt, vm::u::STACK_BASE - riscv::PGSIZE, riscv::PTE_R)
                                  .has_value());
                KTEST_EXPECT(!vm::u::translate(pt, vm::u::STACK_TOP, riscv::PTE_R).has_value());

                uint64_t empty_frame[2]{1, 1};
                KTEST_ASSERT(vm::copy_from_user(pt,
                                                empty_frame,
                                                proc::INITIAL_USER_SP,
                                                sizeof(empty_frame)));
                KTEST_EXPECT_EQ(empty_frame[0], uint64_t{0});
                KTEST_EXPECT_EQ(empty_frame[1], uint64_t{0});
            }
            KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
        }

        // 2b. Creating directly from an open fs::OpenFile with explicit process name,
        //     and from a relative path using custom vfs_context, pre-built FdTable,
        //     and explicit process name override.
        {
            KTEST_ASSERT_OK_INTO(auto file, ns->open("/bin/toolbox", fs::OpenMode::Read));
            KTEST_ASSERT_OK_INTO(proc::user_program created,
                                 proc::create_user_program(*file, "custom_toolbox"));
            KTEST_EXPECT_EQ(created.process->name(), std::string_view{"custom_toolbox"});
            KTEST_EXPECT(range_contains(vm::u::BASE, vm::u::LOAD_LIMIT, created.entry));

            constexpr std::string_view long_name{"process_name_longer_than_limit"};
            KTEST_ASSERT_OK_INTO(proc::user_program truncated,
                                 proc::create_user_program(*file, long_name));
            constexpr std::string_view expected_name{long_name.data(), uapi::PROC_NAME_MAX - 1};
            KTEST_EXPECT_EQ(truncated.process->name(), expected_name);
        }
        {
            KTEST_ASSERT_OK_INTO(auto bin_chan, ns->walk("/bin"));
            KTEST_ASSERT_OK_INTO(auto stdio_fds, proc::make_console_stdio_fds(ns));
            KTEST_EXPECT_EQ(stdio_fds->count(), size_t{3});

            KTEST_ASSERT_OK_INTO(proc::user_program created,
                                 proc::create_user_program("toolbox",
                                                           std::move(stdio_fds),
                                                           proc::vfs_context{ns, bin_chan},
                                                           "rel_toolbox"));
            KTEST_EXPECT_EQ(created.process->name(), std::string_view{"rel_toolbox"});
            KTEST_EXPECT_EQ(created.process->cwd()->path(), std::string_view{"/bin"});
            KTEST_EXPECT_EQ(created.process->fds().count(), size_t{3});
            KTEST_EXPECT(created.process->fds().get<RefPtr<fs::OpenFile>>(uapi::STDIN_FD));
            KTEST_EXPECT(created.process->fds().get<RefPtr<fs::OpenFile>>(uapi::STDOUT_FD));
            KTEST_EXPECT(created.process->fds().get<RefPtr<fs::OpenFile>>(uapi::STDERR_FD));
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 2c. Dropping a non-empty pre-built FdTable on a create_user_program error
        //     path automatically releases its descriptors via ~FdTable().
        {
            constexpr const char* EPHEM_PATH = "/tmp/fd_drop_on_exec_err";
            KTEST_ASSERT_OK_INTO(auto ephem,
                                 ns->create(EPHEM_PATH,
                                            fs::OpenMode::ReadWrite | fs::OpenMode::RemoveOnClose,
                                            fs::Mode::DefaultFile));
            UniquePtr<proc::FdTable> fds = make_unique<proc::FdTable>();
            KTEST_ASSERT_OK(fds->insert(std::move(ephem)));
            KTEST_EXPECT_OK(ns->stat(EPHEM_PATH));

            KTEST_EXPECT_ERR(proc::create_user_program("/bin/no_such_prog", std::move(fds)),
                             uapi::err::NOENT);
            KTEST_EXPECT_ERR(ns->stat(EPHEM_PATH), uapi::err::NOENT);
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 3. Error paths: empty path -> INVAL, directory -> ISDIR, stream -> NOEXEC, non-ELF ->
        // NOEXEC.
        KTEST_EXPECT_ERR(proc::create_user_program(""), uapi::err::INVAL);
        {
            KTEST_ASSERT_OK_INTO(auto dir_file, ns->open("/bin", fs::OpenMode::Read));
            KTEST_EXPECT_ERR(elf::load_user_elf(*dir_file), uapi::err::ISDIR);
            KTEST_EXPECT_ERR(proc::create_user_program("/bin"), uapi::err::ISDIR);
        }
        {
            KTEST_ASSERT_OK_INTO(auto null_file, ns->open("/dev/null", fs::OpenMode::Read));
            KTEST_EXPECT_ERR(elf::load_user_elf(*null_file), uapi::err::NOEXEC);
            KTEST_EXPECT_ERR(proc::create_user_program("/dev/null"), uapi::err::NOEXEC);
        }
        {
            constexpr const char* BAD_ELF_PATH = "/tmp/not_an_elf";
            KTEST_ASSERT_OK_INTO(auto bad_file,
                                 ns->create(BAD_ELF_PATH,
                                            fs::OpenMode::ReadWrite | fs::OpenMode::RemoveOnClose,
                                            fs::Mode::DefaultFile));
            const char junk[] = "not an elf image";
            const auto written = bad_file->write(std::as_bytes(std::span{junk, sizeof(junk) - 1}));
            KTEST_ASSERT_OK(written);
            KTEST_EXPECT_ERR(elf::load_user_elf(*bad_file), uapi::err::NOEXEC);
            KTEST_EXPECT_ERR(proc::create_user_program(BAD_ELF_PATH), uapi::err::NOEXEC);
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
    }

    [[= ktest::test]] static void fs_programs_run_and_kill() {
        const size_t baseline_procs = proc::user_process_count();

        // 1. Spawn `/bin/toolbox ps` via spawn_user_program(path, argv,
        //    make_console_stdio_fds()) and verify clean exit.
        {
            KTEST_ASSERT_OK_INTO(auto stdio_fds, proc::make_console_stdio_fds());
            const std::string_view argv[] = {"/bin/toolbox", "ps"};
            KTEST_ASSERT_OK_INTO(
                auto ps,
                proc::spawn_user_program("/bin/toolbox", argv, std::move(stdio_fds)));
            const proc::exit_status st = ps->wait();
            KTEST_EXPECT_EQ(st.code, int64_t{0});
            KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 1b. Spawn via OpenFile& overload with custom name, and verify error
        //     cleanup when the initial stack setup rejects oversized argv.
        {
            RefPtr<fs::Namespace> ns = fs::root_namespace();
            KTEST_ASSERT_OK_INTO(auto file, ns->open("/bin/toolbox", fs::OpenMode::Read));
            KTEST_ASSERT_OK_INTO(auto stdio_fds, proc::make_console_stdio_fds(ns));
            const std::string_view argv[] = {"open_toolbox", "ps"};
            KTEST_ASSERT_OK_INTO(
                auto ps,
                proc::spawn_user_program(*file, argv, "open_toolbox", std::move(stdio_fds)));
            KTEST_EXPECT_EQ(ps->name(), std::string_view{"open_toolbox"});
            const proc::exit_status st = ps->wait();
            KTEST_EXPECT_EQ(st.code, int64_t{0});
            KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});

            std::string_view too_many[uapi::MAX_ARGC + 1]{};
            for(auto& sv: too_many) {
                sv = "a";
            }
            KTEST_ASSERT_OK_INTO(auto fail_fds, proc::make_console_stdio_fds(ns));
            KTEST_EXPECT_ERR(
                proc::spawn_user_program("/bin/toolbox", too_many, std::move(fail_fds)),
                uapi::err::TOOBIG);
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 2. Run multi-threaded `/tests/mtdemo` with default empty argv (argc=0),
        //    exercising `thread_create`, `getpid`, `gettid`, `yield`, and `thread_exit`.
        {
            KTEST_ASSERT_OK_INTO(auto mt, proc::spawn_user_program("/tests/mtdemo"));
            const proc::exit_status st = mt->wait();
            KTEST_EXPECT_EQ(st.code, int64_t{0});
            KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 3. Run `/tests/spin`, verify it appears in `snapshot_processes()`, then kill it.
        {
            KTEST_ASSERT_OK_INTO(auto spin, proc::spawn_user_program("/tests/spin"));
            const proc::Pid spin_pid = spin->pid();

            uapi::proc_info snap[32]{};
            const size_t count = proc::snapshot_processes(snap);
            bool found_kernel = false;
            bool found_spin = false;
            for(size_t i = 0; i < count; ++i) {
                if(snap[i].pid == proc::KERNEL_PID) {
                    found_kernel = (strcmp(snap[i].name, "kernel") == 0);
                } else if(snap[i].pid == spin_pid) {
                    found_spin = (strcmp(snap[i].name, "spin") == 0) &&
                                 (snap[i].state == static_cast<uint32_t>(uapi::ProcState::Alive)) &&
                                 (snap[i].thread_count == 1);
                }
            }
            KTEST_EXPECT(found_kernel);
            KTEST_EXPECT(found_spin);

            spin->terminate(-9);
            const proc::exit_status st = spin->wait();
            KTEST_EXPECT_EQ(st.code, int64_t{-9});
            KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
    }

    [[= ktest::test]] static void toolbox_applets() {
        const size_t baseline_procs = proc::user_process_count();
        RefPtr<fs::Namespace> ns = fs::root_namespace();

        constexpr PathView OUT_PATH = "/tmp/tb_out";
        constexpr PathView ERR_PATH = "/tmp/tb_err";
        constexpr PathView ECHO_PATH = "/tmp/tb_echo";
        constexpr PathView TB_DIR = "/tmp/tb_dir";
        constexpr PathView TB_FILE = "/tmp/tb_dir/file";
        constexpr PathView TB_RENAMED = "/tmp/tb_dir/renamed";

        static constexpr std::string_view APPLETS[] = {
            "help",
            "echo",
            "pwd",
            "ls",
            "cat",
            "mkdir",
            "rm",
            "mv",
            "stat",
            "touch",
            "kill",
            "poweroff",
            "ps",
        };

        struct text_buf {
            char data[1024]{};
            size_t size = 0;

            [[nodiscard]] std::string_view view() const noexcept {
                return std::string_view{data, size};
            }
        };

        auto read_text = [&](PathView path, text_buf& out) -> bool {
            out.size = 0;
            auto file = ns->open(path, fs::OpenMode::Read);
            if(!file.has_value()) {
                return false;
            }
            const auto n =
                (*file)->read(std::as_writable_bytes(std::span{out.data, sizeof(out.data) - 1}));
            if(!n.has_value()) {
                return false;
            }
            out.size = *n;
            out.data[out.size] = '\0';
            return true;
        };

        // Capture stdout/stderr to `/tmp` files while stdin reads `/dev/null`, so
        // every invocation is isolated from the console and from earlier runs.
        auto make_capture_fds = [&](PathView out_path,
                                    PathView err_path) -> Result<UniquePtr<proc::FdTable>> {
            (void)ns->remove(out_path);
            (void)ns->remove(err_path);
            auto null_file = ns->open("/dev/null", fs::OpenMode::Read);
            if(!null_file.has_value()) {
                return std::unexpected(null_file.error());
            }
            auto out_file = ns->create(out_path, fs::OpenMode::Write, fs::Mode::DefaultFile);
            if(!out_file.has_value()) {
                return std::unexpected(out_file.error());
            }
            auto err_file = ns->create(err_path, fs::OpenMode::Write, fs::Mode::DefaultFile);
            if(!err_file.has_value()) {
                return std::unexpected(err_file.error());
            }
            UniquePtr<proc::FdTable> fds = make_unique<proc::FdTable>();
            if(!fds->insert_at(uapi::STDIN_FD, RefPtr<fs::OpenFile>{*null_file}) ||
               !fds->insert_at(uapi::STDOUT_FD, RefPtr<fs::OpenFile>{*out_file}) ||
               !fds->insert_at(uapi::STDERR_FD, RefPtr<fs::OpenFile>{*err_file})) {
                return std::unexpected(uapi::err::MFILE);
            }
            return fds;
        };

        auto run_toolbox = [&](std::span<const std::string_view> argv,
                               PathView cwd_path,
                               PathView out_path,
                               PathView err_path,
                               text_buf& out_text,
                               text_buf& err_text) -> std::optional<proc::exit_status> {
            auto fds = make_capture_fds(out_path, err_path);
            if(!fds.has_value()) {
                return std::nullopt;
            }
            proc::vfs_context vfs = proc::root_vfs();
            if(!cwd_path.empty()) {
                auto cwd = ns->walk(cwd_path);
                if(!cwd.has_value()) {
                    return std::nullopt;
                }
                vfs = proc::vfs_context{ns, *cwd};
            }
            auto spawned = proc::spawn_user_program("/bin/toolbox", argv, std::move(*fds), vfs);
            if(!spawned.has_value()) {
                return std::nullopt;
            }
            const proc::exit_status st = (*spawned)->wait();
            if(!read_text(out_path, out_text) || !read_text(err_path, err_text)) {
                return std::nullopt;
            }
            return st;
        };

        auto run_toolbox_ok = [&](std::span<const std::string_view> argv,
                                  PathView cwd_path,
                                  PathView out_path,
                                  text_buf& out_text,
                                  text_buf& err_text) -> bool {
            auto st = run_toolbox(argv, cwd_path, out_path, ERR_PATH, out_text, err_text);
            if(!st.has_value()) {
                return false;
            }
            KTEST_EXPECT_EQ(st->code, int64_t{0});
            KTEST_EXPECT_EQ(st->fault_cause, uint64_t{0});
            KTEST_EXPECT_EQ(err_text.size, size_t{0});
            return true;
        };

        // Keep the 1 KiB capture buffers in static storage so this test's kernel
        // stack frame stays comparable to the other spawn tests.
        static text_buf out{};
        static text_buf err{};

        // 1. `toolbox` with no applet (argc=1) and explicit `help` both print the
        //    full applet list and exit 0.
        {
            const std::string_view argv[] = {"/bin/toolbox"};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            bool listed_all = true;
            for(const std::string_view name: APPLETS) {
                listed_all = listed_all && (out.view().find(name) != std::string_view::npos);
            }
            KTEST_EXPECT(listed_all);
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "help"};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            bool listed_all = true;
            for(const std::string_view name: APPLETS) {
                listed_all = listed_all && (out.view().find(name) != std::string_view::npos);
            }
            KTEST_EXPECT(listed_all);
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "--help"};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT(out.view().find("applets:") != std::string_view::npos);
        }
        {
            // BusyBox-style argv[0] dispatch: the basename of argv[0] selects the
            // applet even when the executable itself is `/bin/toolbox`.
            const std::string_view argv[] = {"ps"};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT(out.view().find("PID") != std::string_view::npos);
        }

        // 2. Unknown applet reports to stderr and exits 1.
        {
            const std::string_view argv[] = {"/bin/toolbox", "no_such_applet"};
            auto st = run_toolbox(argv, {}, OUT_PATH, ERR_PATH, out, err);
            KTEST_ASSERT_OK(st);
            KTEST_EXPECT_EQ(st->code, int64_t{1});
            KTEST_EXPECT_EQ(st->fault_cause, uint64_t{0});
            KTEST_EXPECT(err.view().find("no_such_applet") != std::string_view::npos);
            KTEST_EXPECT(err.view().find("not found") != std::string_view::npos);
            KTEST_EXPECT_EQ(out.size, size_t{0});
        }

        // 3. File applets operate on the VFS and write their output to fd 1.
        {
            const std::string_view argv[] = {"/bin/toolbox", "mkdir", TB_DIR};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            const auto dir_st = ns->stat(TB_DIR);
            KTEST_ASSERT_OK(dir_st);
            KTEST_EXPECT(fs::is_dir(dir_st->id));
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "touch", TB_FILE};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            const auto file_st = ns->stat(TB_FILE);
            KTEST_ASSERT_OK(file_st);
            KTEST_EXPECT(!fs::is_dir(file_st->id));
            KTEST_EXPECT_EQ(file_st->length, uint64_t{0});
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "echo", "hello", "toolbox"};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, ECHO_PATH, out, err));
            KTEST_EXPECT_EQ(out.view(), std::string_view{"hello toolbox\n"});
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "mv", TB_FILE, TB_RENAMED};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT_ERR(ns->stat(TB_FILE), uapi::err::NOENT);
            const auto renamed_st = ns->stat(TB_RENAMED);
            KTEST_ASSERT_OK(renamed_st);
            KTEST_EXPECT(!fs::is_dir(renamed_st->id));
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "stat", TB_RENAMED};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT(out.view().find(TB_RENAMED) != std::string_view::npos);
            KTEST_EXPECT(out.view().find("renamed") != std::string_view::npos);
            KTEST_EXPECT(out.view().find("file") != std::string_view::npos);
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "ls", TB_DIR};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT(out.view().find("renamed") != std::string_view::npos);
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "cat", ECHO_PATH};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT_EQ(out.view(), std::string_view{"hello toolbox\n"});
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "pwd"};
            KTEST_ASSERT(run_toolbox_ok(argv, TB_DIR, OUT_PATH, out, err));
            KTEST_EXPECT_EQ(out.view(), std::string_view{"/tmp/tb_dir\n"});
        }

        // 4. Applet usage and tool errors exit 1 with diagnostics on stderr.
        {
            const std::string_view argv[] = {"/bin/toolbox", "cat"};
            auto st = run_toolbox(argv, {}, OUT_PATH, ERR_PATH, out, err);
            KTEST_ASSERT_OK(st);
            KTEST_EXPECT_EQ(st->code, int64_t{1});
            KTEST_EXPECT_EQ(st->fault_cause, uint64_t{0});
            KTEST_EXPECT(err.view().find("usage") != std::string_view::npos);
            KTEST_EXPECT_EQ(out.size, size_t{0});
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "cat", "/tmp/tb_missing"};
            auto st = run_toolbox(argv, {}, OUT_PATH, ERR_PATH, out, err);
            KTEST_ASSERT_OK(st);
            KTEST_EXPECT_EQ(st->code, int64_t{1});
            KTEST_EXPECT_EQ(st->fault_cause, uint64_t{0});
            KTEST_EXPECT(err.view().find("/tmp/tb_missing") != std::string_view::npos);
            KTEST_EXPECT_EQ(out.size, size_t{0});
        }

        // 5. `rm` removes the file applet artifacts.
        {
            const std::string_view argv[] = {"/bin/toolbox", "rm", TB_RENAMED};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT_ERR(ns->stat(TB_RENAMED), uapi::err::NOENT);
        }
        {
            const std::string_view argv[] = {"/bin/toolbox", "rm", TB_DIR};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT_ERR(ns->stat(TB_DIR), uapi::err::NOENT);
        }

        // 6. Process applet `ps` lists live processes and exits 0.
        {
            const std::string_view argv[] = {"/bin/toolbox", "ps"};
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));
            KTEST_EXPECT(out.view().find("PID") != std::string_view::npos);
            KTEST_EXPECT(out.view().find("STATE") != std::string_view::npos);
            KTEST_EXPECT(out.view().find("toolbox") != std::string_view::npos);
        }

        // 7. Process applet `kill <pid>` terminates a running `/tests/spin` with -9.
        {
            KTEST_ASSERT_OK_INTO(proc::ProcessHandle spin, proc::spawn_user_program("/tests/spin"));
            const proc::Pid spin_pid = spin->pid();

            char pid_buf[24]{};
            const size_t pid_len = format_to(std::span<char>{pid_buf}, "{}", spin_pid);
            KTEST_ASSERT_GT(pid_len, size_t{0});
            KTEST_ASSERT_LT(pid_len, sizeof(pid_buf));

            const std::string_view argv[] = {
                "/bin/toolbox",
                "kill",
                std::string_view{pid_buf, pid_len},
            };
            KTEST_ASSERT(run_toolbox_ok(argv, {}, OUT_PATH, out, err));

            const proc::exit_status spin_st = spin->wait();
            KTEST_EXPECT_EQ(spin_st.code, int64_t{-9});
            KTEST_EXPECT_EQ(spin_st.fault_cause, uint64_t{0});
            spin.reset();
        }

        (void)ns->remove(OUT_PATH);
        (void)ns->remove(ERR_PATH);
        (void)ns->remove(ECHO_PATH);
        KTEST_ASSERT(ktest::wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == baseline_procs; }));
    }

    [[= ktest::test]] static void fd_table_limits_and_cleanup() {
        const size_t baseline_procs = proc::user_process_count();

        const uint32_t dummy_prog[] = {
            rv_addi(A0, X0, 0),
            rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::EXIT_GROUP)),
            RV_ECALL,
        };
        vm::UniquePageTable pt = make_simple_user_pagetable(dummy_prog);
        KTEST_ASSERT(static_cast<bool>(pt));

        proc::ProcessHandle target = proc::Process::create(std::move(pt), "target");
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        {
            proc::FdTable table{};
            for(size_t i = 0; i < proc::MAX_FDS; ++i) {
                const std::optional<uapi::Fd> h = table.insert(proc::ProcessHandle{target});
                KTEST_ASSERT_OK(h);
                KTEST_EXPECT_EQ(*h, static_cast<uapi::Fd>(i));
            }
            KTEST_EXPECT_EQ(table.count(), proc::MAX_FDS);

            // Table full: next insert and dup must fail without taking ownership.
            KTEST_EXPECT(!table.insert(proc::ProcessHandle{target}).has_value());
            KTEST_EXPECT(!table.reserve().has_value());
            KTEST_EXPECT_ERR(table.dup(0), uapi::err::MFILE);

            // Out-of-range insert_at must fail without consuming the fd object.
            KTEST_EXPECT(!table.insert_at(-1, proc::ProcessHandle{target}));
            KTEST_EXPECT(!table.insert_at(static_cast<uapi::Fd>(proc::MAX_FDS),
                                          proc::ProcessHandle{target}));

            // Closing slot 5 lets the next insert reuse `5`.
            constexpr uapi::Fd MID = 5;
            KTEST_EXPECT(table.close(MID));
            KTEST_EXPECT(!table.close(MID));
            KTEST_EXPECT(!table.close(-1));
            KTEST_EXPECT(!table.close(static_cast<uapi::Fd>(proc::MAX_FDS)));
            KTEST_EXPECT(!table.get<proc::ProcessHandle>(MID));

            const std::optional<uapi::Fd> reused = table.insert(proc::ProcessHandle{target});
            KTEST_ASSERT_OK(reused);
            KTEST_EXPECT_EQ(*reused, MID);
            KTEST_EXPECT_EQ(table.get<proc::ProcessHandle>(MID).get(), target.get());

            // Generic dup / dup2 across ProcessHandle and fs::OpenFile.
            KTEST_ASSERT_OK_INTO(auto devnull,
                                 fs::root_namespace()->open("/dev/null", fs::OpenMode::ReadWrite));
            KTEST_ASSERT(table.insert_at(1, RefPtr<fs::OpenFile>{devnull}));
            KTEST_EXPECT_EQ(table.count(), proc::MAX_FDS);
            KTEST_EXPECT_EQ(table.get<RefPtr<fs::OpenFile>>(1).get(), devnull.get());
            KTEST_EXPECT(!table.get<proc::ProcessHandle>(1));

            // Close slot 2 and dup slot 1 (OpenFile) -> should land on slot 2.
            KTEST_EXPECT(table.close(2));
            KTEST_ASSERT_OK_INTO(const uapi::Fd dup_file, table.dup(1));
            KTEST_EXPECT_EQ(dup_file, uapi::Fd{2});
            KTEST_EXPECT_EQ(table.get<RefPtr<fs::OpenFile>>(2).get(), devnull.get());

            // dup2 self no-op on both ProcessHandle and OpenFile.
            {
                KTEST_ASSERT_OK_INTO(const uapi::Fd d0, table.dup2(0, 0));
                KTEST_EXPECT_EQ(d0, uapi::Fd{0});
                KTEST_ASSERT_OK_INTO(const uapi::Fd d1, table.dup2(1, 1));
                KTEST_EXPECT_EQ(d1, uapi::Fd{1});
            }

            // dup2 replacing occupied slot (ProcessHandle onto OpenFile, and vice versa).
            {
                KTEST_ASSERT_OK_INTO(const uapi::Fd d2, table.dup2(0, 2));
                KTEST_EXPECT_EQ(d2, uapi::Fd{2});
                KTEST_EXPECT_EQ(table.get<proc::ProcessHandle>(2).get(), target.get());
                KTEST_EXPECT(!table.get<RefPtr<fs::OpenFile>>(2));
                KTEST_EXPECT_EQ(table.count(), proc::MAX_FDS);

                KTEST_ASSERT_OK_INTO(const uapi::Fd d0, table.dup2(1, 0));
                KTEST_EXPECT_EQ(d0, uapi::Fd{0});
                KTEST_EXPECT_EQ(table.get<RefPtr<fs::OpenFile>>(0).get(), devnull.get());
                KTEST_EXPECT_EQ(table.count(), proc::MAX_FDS);
            }

            // dup / dup2 invalid descriptors.
            KTEST_EXPECT_ERR(table.dup(-1), uapi::err::BADF);
            KTEST_EXPECT_ERR(table.dup2(1, -1), uapi::err::BADF);
            KTEST_EXPECT_ERR(table.dup2(1, static_cast<uapi::Fd>(proc::MAX_FDS)), uapi::err::BADF);
            KTEST_EXPECT(table.close(3));
            KTEST_EXPECT_ERR(table.dup(3), uapi::err::BADF);
            KTEST_EXPECT_ERR(table.dup2(3, 4), uapi::err::BADF);

            // FdTable::clone() snapshots default 0/1/2 + fd_map overrides/closes,
            // and rejects invalid descriptors or closed parent fds.
            {
                const uapi::spawn_fd_map map[] = {
                    {.child_fd = 2, .parent_fd = uapi::INVALID_FD},
                    {.child_fd = 5, .parent_fd = 0               },
                };
                KTEST_ASSERT_OK_INTO(auto cloned, table.clone(map));
                KTEST_EXPECT_EQ(cloned->count(), size_t{3});
                KTEST_EXPECT_EQ(cloned->get<RefPtr<fs::OpenFile>>(0).get(), devnull.get());
                KTEST_EXPECT_EQ(cloned->get<RefPtr<fs::OpenFile>>(1).get(), devnull.get());
                KTEST_EXPECT(!cloned->get_any(2).has_value());
                KTEST_EXPECT_EQ(cloned->get<RefPtr<fs::OpenFile>>(5).get(), devnull.get());
                // Leaving `*cloned` non-empty at scope exit exercises ~FdTable() auto-clear.

                const uapi::spawn_fd_map closed_parent[] = {
                    {.child_fd = 1, .parent_fd = 3},
                };
                KTEST_EXPECT_ERR(table.clone(closed_parent), uapi::err::BADF);
                const uapi::spawn_fd_map bad_child[] = {
                    {.child_fd = -1, .parent_fd = 0},
                };
                KTEST_EXPECT_ERR(table.clone(bad_child), uapi::err::BADF);
            }

            table.clear();
            KTEST_EXPECT_EQ(table.count(), size_t{0});

            // reserve() occupies the lowest free slot with FdReservation and
            // returns an RAII handle that releases the slot on destruction unless
            // insert() installs an object into the slot.
            {
                std::optional<proc::ReservedFd> slot = table.reserve();
                KTEST_ASSERT_OK(slot);
                const uapi::Fd fd = slot->fd();
                KTEST_EXPECT_EQ(fd, uapi::Fd{0});
                KTEST_EXPECT_EQ(table.count(), size_t{1});
                const std::optional<proc::FdObject> placeholder = table.get_any(fd);
                KTEST_ASSERT_OK(placeholder);
                KTEST_EXPECT(std::holds_alternative<proc::FdReservation>(*placeholder));
                KTEST_EXPECT_ERR(table.dup(fd), uapi::err::BADF);
                KTEST_EXPECT_EQ(slot->insert(proc::ProcessHandle{target}), fd);
                KTEST_EXPECT_EQ(table.count(), size_t{1});
                KTEST_EXPECT_EQ(table.get<proc::ProcessHandle>(fd).get(), target.get());
            }
            KTEST_EXPECT_EQ(table.count(), size_t{1});
            {
                std::optional<proc::ReservedFd> slot = table.reserve();
                KTEST_ASSERT_OK(slot);
                KTEST_EXPECT_EQ(slot->fd(), uapi::Fd{1});
                KTEST_EXPECT_EQ(table.count(), size_t{2});
            }
            KTEST_EXPECT_EQ(table.count(), size_t{1});
            table.clear();
            KTEST_EXPECT_EQ(table.count(), size_t{0});
        }

        target->terminate(0);
        target.reset();
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
    }

    [[= ktest::test]] static void fd_process_and_thread_syscalls() {
        const size_t baseline_procs = proc::user_process_count();

        vm::UniquePageTable pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(pt));

        phymem::UniquePage code_pa = phymem::alloc();
        phymem::UniquePage data_pa = phymem::alloc();
        phymem::UniquePage stack_pa = phymem::alloc();
        phymem::UniquePage worker_stack_pa = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(code_pa) && static_cast<bool>(data_pa) &&
                     static_cast<bool>(stack_pa) && static_cast<bool>(worker_stack_pa));

        auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
        auto* const data_dst = to_pointer<char>(vm::k::p2v(data_pa.get()));
        memset(code_dst, 0, riscv::PGSIZE);
        memset(data_dst, 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(worker_stack_pa.get())), 0, riscv::PGSIZE);

        // Data page layout (relative to S1 = TEST_DATA_VA):
        //   0..15   : "/bin/toolbox"
        //   16..31  : "/tests/spin"
        //   32..47  : "/bin/nope"
        //   64..71  : uint64_t child_pid
        //   80..95  : uapi::wait_status status
        //   128..135: uint64_t worker_arg_seen (written by sibling thread)
        //   160..199: uapi::spawn_opts pid_opts (pid_out -> TEST_DATA_VA + OFF_PID)
        //   256..895: uapi::proc_info proc_buf[16]
        constexpr int32_t OFF_TOOLBOX = 0;
        constexpr int32_t OFF_SPIN = 16;
        constexpr int32_t OFF_NOPE = 32;
        constexpr int32_t OFF_PID = 64;
        constexpr int32_t OFF_STATUS = 80;
        constexpr int32_t OFF_WORKER_ARG = 128;
        constexpr int32_t OFF_SPAWN_OPTS = 160;
        constexpr int32_t OFF_PROC_BUF = 256;
        constexpr int32_t WORKER_CODE_OFF = 0x800;  // 2048 bytes into TEST_CODE_VA
        constexpr Vaddr WORKER_STACK_PAGE_VA = vm::u::STACK_TOP - 3 * riscv::PGSIZE;

        memcpy(data_dst + OFF_TOOLBOX, "/bin/toolbox", 12);
        memcpy(data_dst + OFF_SPIN, "/tests/spin", 11);
        memcpy(data_dst + OFF_NOPE, "/bin/nope", 9);
        const uapi::spawn_opts pid_opts{
            .argv = {},
            .argc = 0,
            .fd_map = {},
            .fd_map_count = 0,
            .pid_out = uapi::UserPtr<uint64_t>{to_uint64(TEST_DATA_VA + OFF_PID)},
        };
        memcpy(data_dst + OFF_SPAWN_OPTS, &pid_opts, sizeof(pid_opts));

        // Worker thread at TEST_CODE_VA + WORKER_CODE_OFF:
        //   Receives `arg` in a0, stores it to TEST_DATA_VA + OFF_WORKER_ARG,
        //   then exits ONLY itself via `EXIT()`.
        {
            ProgBuilder w{code_dst + (WORKER_CODE_OFF / 4)};
            // `auipc t0, 0x10` at TEST_CODE_VA + 0x800 yields TEST_DATA_VA + 0x800;
            // subtract 0x800 (-2048) to recover TEST_DATA_VA.
            w.emit(rv_auipc(T0, 0x10));
            w.emit(rv_addi(T0, T0, -WORKER_CODE_OFF));
            w.emit(rv_sd(A0, T0, OFF_WORKER_ARG));
            w.syscall(uapi::sys::EXIT);
        }

        // Main thread at TEST_CODE_VA:
        //   S1 = TEST_DATA_VA, S2 = self_pid, S3 = self_tid, S4 = h_ps, S5 = h_spin/self
        ProgBuilder p{code_dst};
        p.emit(rv_auipc(S1, 0x10));

        // 1. GETPID, GETTID, SCHED_YIELD
        p.syscall(uapi::sys::GETPID);
        p.fail_if_lt(A0, 1, 101);
        p.mv(S2, A0);

        p.syscall(uapi::sys::GETTID);
        p.fail_if_lt(A0, 1, 102);
        p.mv(S3, A0);

        p.syscall(uapi::sys::SCHED_YIELD);
        p.fail_if_ne(A0, 0, 103);

        // 2. SPAWN error paths: unknown program, empty name, bad name ptr, bad pid_out ptr
        p.emit(rv_addi(A0, S1, OFF_NOPE));
        p.li_small(A1, 9);
        p.li_small(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOENT), 104);

        p.emit(rv_addi(A0, S1, OFF_TOOLBOX));
        p.li_small(A1, 0);
        p.li_small(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 105);

        p.emit(rv_lui(A0, 0x10000));
        p.li_small(A1, 12);
        p.li_small(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::FAULT), 106);

        p.emit(rv_addi(A0, S1, OFF_TOOLBOX));
        p.li_small(A1, 12);
        p.emit(rv_lui(A2, 0x10000));
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::FAULT), 107);

        // 3. SPAWN "/bin/toolbox" (default argv prints help, exit 0), bad status
        //    ptr -> FAULT, valid WAIT (twice -> idempotent), CLOSE (twice)
        p.emit(rv_addi(A0, S1, OFF_TOOLBOX));
        p.li_small(A1, 12);
        p.emit(rv_addi(A2, S1, OFF_SPAWN_OPTS));
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 108);
        p.mv(S4, A0);

        p.mv(A0, S4);
        p.emit(rv_lui(A1, 0x10000));
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::FAULT), 109);

        p.mv(A0, S4);
        p.emit(rv_addi(A1, S1, OFF_STATUS));
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 110);
        p.emit(rv_ld(T0, S1, OFF_STATUS));
        p.fail_if_ne(T0, 0, 111);
        p.emit(rv_ld(T0, S1, OFF_STATUS + 8));
        p.fail_if_ne(T0, 0, 112);

        // Repeat WAIT on same open fd must still succeed with status 0.
        p.mv(A0, S4);
        p.emit(rv_addi(A1, S1, OFF_STATUS));
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 113);

        p.mv(A0, S4);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 114);

        p.mv(A0, S4);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 115);

        p.mv(A0, S4);
        p.li_small(A1, 0);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 116);

        p.li_small(A0, -1);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 117);

        // 4. SPAWN "/tests/spin", close original fd, OPEN_PROCESS(spin_pid), KILL(-9), WAIT, CLOSE
        p.emit(rv_addi(A0, S1, OFF_SPIN));
        p.li_small(A1, 11);
        p.emit(rv_addi(A2, S1, OFF_SPAWN_OPTS));
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 118);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 119);

        p.li_small(A0, 0);
        p.syscall(uapi::sys::OPEN_PROCESS);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::PERM), 120);

        p.li_small(A0, 999);
        p.syscall(uapi::sys::OPEN_PROCESS);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SRCH), 121);

        p.emit(rv_ld(A0, S1, OFF_PID));
        p.syscall(uapi::sys::OPEN_PROCESS);
        p.fail_if_lt(A0, 0, 122);
        p.mv(S5, A0);

        p.mv(A0, S5);
        p.li_small(A1, -9);
        p.syscall(uapi::sys::KILL);
        p.fail_if_ne(A0, 0, 123);

        p.mv(A0, S5);
        p.emit(rv_addi(A1, S1, OFF_STATUS));
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 124);
        p.emit(rv_ld(T0, S1, OFF_STATUS));
        p.fail_if_ne(T0, -9, 125);

        p.mv(A0, S5);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 126);

        // 5. OPEN_PROCESS(self) + self-WAIT -> INVAL (intentionally leave self fd open!)
        p.mv(A0, S2);
        p.syscall(uapi::sys::OPEN_PROCESS);
        p.fail_if_lt(A0, 0, 127);
        p.mv(S5, A0);

        p.mv(A0, S5);
        p.li_small(A1, 0);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 128);

        // 6. PROC_LIST: query count, bad ptr -> FAULT, valid snapshot
        p.li_small(A0, 0);
        p.li_small(A1, 0);
        p.syscall(uapi::sys::PROC_LIST);
        p.fail_if_lt(A0, 2, 129);

        p.emit(rv_lui(A0, 0x10000));
        p.li_small(A1, 4);
        p.syscall(uapi::sys::PROC_LIST);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::FAULT), 130);

        p.emit(rv_addi(A0, S1, OFF_PROC_BUF));
        p.li_small(A1, 16);
        p.syscall(uapi::sys::PROC_LIST);
        p.fail_if_lt(A0, 2, 131);

        // 7. THREAD_CREATE error checks + sibling thread with arg 0x5a + per-thread EXIT
        // Compute worker_pc into S6 = TEST_CODE_VA + WORKER_CODE_OFF.
        // Note: S1 is TEST_DATA_VA = TEST_CODE_VA + 0x10000.
        // Build TEST_CODE_VA + WORKER_CODE_OFF via auipc + addi offset relative to current PC.
        {
            const int32_t pc_off = static_cast<int32_t>(p.count * 4);
            p.emit(rv_auipc(S6, 0));
            p.emit(rv_addi(S6, S6, WORKER_CODE_OFF - pc_off));
        }

        // Misaligned entry -> INVAL
        p.emit(rv_addi(A0, S6, 1));
        p.mv(A1, 2);  // current sp (16-byte aligned)
        p.li_small(A2, 0);
        p.syscall(uapi::sys::THREAD_CREATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 132);

        // Misaligned stack -> INVAL
        p.mv(A0, S6);
        p.emit(rv_addi(A1, 2, -8));
        p.li_small(A2, 0);
        p.syscall(uapi::sys::THREAD_CREATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 133);

        // Non-executable entry -> FAULT
        p.mv(A0, S1);
        p.mv(A1, 2);
        p.li_small(A2, 0);
        p.syscall(uapi::sys::THREAD_CREATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::FAULT), 134);

        // Spawn valid sibling thread on WORKER_STACK_TOP_VA (= current sp - 2 * PGSIZE).
        // Current sp is USER_STACK_TOP (0x40_0000_0000 - 0x1000), WORKER_STACK_TOP_VA is sp -
        // 0x2000.
        p.mv(A0, S6);
        p.emit(rv_lui(T0, 2));  // T0 = 0x2000
        // sub a1, sp, t0: funct7=0x20, rs2=T0, rs1=2(sp), funct3=0, rd=A1, opcode=0x33
        p.emit((0x20u << 25) | (T0 << 20) | (2u << 15) | (0u << 12) | (A1 << 7) | 0x33u);
        p.li_small(A2, 0x5a);
        p.syscall(uapi::sys::THREAD_CREATE);
        p.fail_if_lt(A0, 1, 135);
        p.fail_if_eq(A0, S3, 136);

        // Poll via SCHED_YIELD until sibling writes 0x5a to OFF_WORKER_ARG.
        {
            const size_t loop_idx = p.count;
            p.syscall(uapi::sys::SCHED_YIELD);
            p.emit(rv_ld(T0, S1, OFF_WORKER_ARG));
            p.li_small(T1, 0x5a);
            const int32_t back_off = -static_cast<int32_t>((p.count - loop_idx) * 4);
            p.emit(rv_bne(T0, T1, back_off));
        }

        // 8. Leave an extra waited "/bin/toolbox" fd AND self-fd `S5` unclosed, then
        //    exit via per-thread EXIT() as the last thread (tests automatic fd
        //    table cleanup and default exit status 0).
        p.emit(rv_addi(A0, S1, OFF_TOOLBOX));
        p.li_small(A1, 12);
        p.li_small(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 137);
        p.li_small(A1, 0);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 138);

        p.syscall(uapi::sys::EXIT);

        KTEST_ASSERT_LE(p.count * 4, static_cast<size_t>(WORKER_CODE_OFF));

        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                TEST_STACK_PAGE_VA,
                                std::move(stack_pa),
                                riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                WORKER_STACK_PAGE_VA,
                                std::move(worker_stack_pa),
                                riscv::PTE_R | riscv::PTE_W));
        riscv::fence_i();

        proc::ProcessHandle uproc = proc::Process::create(std::move(pt), "syscall_test");
        (void)uproc->start(TEST_CODE_VA, vm::u::STACK_TOP);

        const proc::exit_status status = uproc->wait();
        KTEST_EXPECT_EQ(status.code, int64_t{0});
        KTEST_EXPECT_EQ(status.fault_cause, uint64_t{0});
        KTEST_EXPECT_EQ(uproc->fds().count(), size_t{0});

        uproc.reset();
        KTEST_ASSERT(ktest::wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == baseline_procs; }));
    }

    [[= ktest::test]] static void umode_syscalls_and_exit() {
        const size_t baseline_procs = proc::user_process_count();

        vm::UniquePageTable pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(pt));

        phymem::UniquePage code_pa = phymem::alloc();
        phymem::UniquePage data_pa = phymem::alloc();
        phymem::UniquePage stack_pa = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(code_pa) && static_cast<bool>(data_pa) &&
                     static_cast<bool>(stack_pa));

        auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
        auto* const data_dst = to_pointer<char>(vm::k::p2v(data_pa.get()));
        memset(code_dst, 0, riscv::PGSIZE);
        memset(data_dst, 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);

        static constexpr char MSG[] = "[ktest-user] ok\n";
        constexpr int32_t MSG_LEN = static_cast<int32_t>(sizeof(MSG) - 1);
        memcpy(data_dst, MSG, sizeof(MSG) - 1);

        // Payload exceeding Ns16550's 128-byte TX ring and syscall's 128-byte
        // staging chunk to exercise schedulable blocking write from U-mode.
        constexpr int32_t BULK_OFFSET = 128;
        constexpr int32_t BULK_LEN = 260;
        memset(data_dst + BULK_OFFSET, '=', BULK_LEN - 1);
        memcpy(data_dst + BULK_OFFSET, "[ktest-user-bulk] ", 18);
        data_dst[BULK_OFFSET + BULK_LEN - 1] = '\n';

        // Straight-line U-mode program starting at TEST_CODE_VA:
        //   s1 = TEST_DATA_VA (= TEST_CODE_VA + 0x10000)
        //   1. write(STDOUT_FD, s1, MSG_LEN)        == MSG_LEN  (else exit 101)
        //   2. write(9, s1, 4)                      == BADF     (else exit 102)
        //   3. write(STDOUT_FD, 0x10000000, 4)      == FAULT    (else exit 103)
        //   4. syscall(777)                         == NOSYS    (else exit 104)
        //   5. write(STDOUT_FD, s1 + 128, BULK_LEN) == BULK_LEN (else exit 105)
        //   exit_group(42)
        // Each check uses `beq a0, t1, +16` to skip the 3-instruction fail exit.
        constexpr int32_t EXIT_NR = static_cast<int32_t>(uapi::sys::EXIT_GROUP);
        const uint32_t prog[] = {
            rv_auipc(S1, 0x10),

            rv_addi(A0, X0, static_cast<int32_t>(uapi::STDOUT_FD)),
            rv_addi(A1, S1, 0),
            rv_addi(A2, X0, MSG_LEN),
            rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::WRITE)),
            RV_ECALL,
            rv_addi(T1, X0, MSG_LEN),
            rv_beq(A0, T1, 16),
            rv_addi(A0, X0, 101),
            rv_addi(A7, X0, EXIT_NR),
            RV_ECALL,

            rv_addi(A0, X0, 9),
            rv_addi(A1, S1, 0),
            rv_addi(A2, X0, 4),
            rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::WRITE)),
            RV_ECALL,
            rv_addi(T1, X0, static_cast<int32_t>(uapi::err::BADF)),
            rv_beq(A0, T1, 16),
            rv_addi(A0, X0, 102),
            rv_addi(A7, X0, EXIT_NR),
            RV_ECALL,

            rv_addi(A0, X0, static_cast<int32_t>(uapi::STDOUT_FD)),
            rv_lui(A1, 0x10000),
            rv_addi(A2, X0, 4),
            rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::WRITE)),
            RV_ECALL,
            rv_addi(T1, X0, static_cast<int32_t>(uapi::err::FAULT)),
            rv_beq(A0, T1, 16),
            rv_addi(A0, X0, 103),
            rv_addi(A7, X0, EXIT_NR),
            RV_ECALL,

            rv_addi(A0, X0, 0),
            rv_addi(A7, X0, 777),
            RV_ECALL,
            rv_addi(T1, X0, static_cast<int32_t>(uapi::err::NOSYS)),
            rv_beq(A0, T1, 16),
            rv_addi(A0, X0, 104),
            rv_addi(A7, X0, EXIT_NR),
            RV_ECALL,

            rv_addi(A0, X0, static_cast<int32_t>(uapi::STDOUT_FD)),
            rv_addi(A1, S1, BULK_OFFSET),
            rv_addi(A2, X0, BULK_LEN),
            rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::WRITE)),
            RV_ECALL,
            rv_addi(T1, X0, BULK_LEN),
            rv_beq(A0, T1, 16),
            rv_addi(A0, X0, 105),
            rv_addi(A7, X0, EXIT_NR),
            RV_ECALL,

            rv_addi(A0, X0, 42),
            rv_addi(A7, X0, EXIT_NR),
            RV_ECALL,
        };
        memcpy(code_dst, prog, sizeof(prog));

        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                TEST_STACK_PAGE_VA,
                                std::move(stack_pa),
                                riscv::PTE_R | riscv::PTE_W));
        riscv::fence_i();

        KTEST_ASSERT_OK_INTO(auto stdio_fds, proc::make_console_stdio_fds());
        proc::ProcessHandle uproc = proc::Process::create(std::move(pt), "", std::move(stdio_fds));
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
        (void)uproc->start(TEST_CODE_VA, vm::u::STACK_TOP);

        const proc::exit_status status = uproc->wait();
        KTEST_EXPECT_EQ(status.code, int64_t{42});
        KTEST_EXPECT_EQ(status.fault_cause, uint64_t{0});

        const std::optional<proc::exit_status> polled = uproc->try_status();
        KTEST_ASSERT_OK(polled);
        KTEST_EXPECT_EQ(polled->code, int64_t{42});
        KTEST_EXPECT_EQ(polled->fault_cause, uint64_t{0});
        KTEST_EXPECT(is_null(uproc->pagetable()));
        KTEST_EXPECT_EQ(uproc->satp(), uint64_t{0});
        KTEST_EXPECT_EQ(uproc->thread_count(), size_t{0});

        uproc.reset();
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
    }

    [[= ktest::test]] static void umode_kernel_access_faults() {
        const size_t baseline_procs = proc::user_process_count();

        // Attempt to read supervisor-only direct-map MMIO/RAM (0x1000_0000) from
        // U-mode. Hardware must raise LOAD_PAGE_FAULT and usertrap must terminate
        // the user process cleanly without panicking the kernel.
        const uint32_t prog[] = {
            rv_lui(T0, 0x10000),
            rv_ld(T1, T0, 0),
            rv_addi(A0, X0, 99),
            rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::EXIT_GROUP)),
            RV_ECALL,
        };
        vm::UniquePageTable pt = make_simple_user_pagetable(prog);
        KTEST_ASSERT(static_cast<bool>(pt));

        proc::ProcessHandle uproc = proc::Process::create(std::move(pt));
        (void)uproc->start(TEST_CODE_VA, vm::u::STACK_TOP);

        const proc::exit_status status = uproc->wait();
        KTEST_EXPECT_EQ(status.fault_cause, riscv::csr::scause::LOAD_PAGE_FAULT);
        KTEST_EXPECT_EQ(status.code, int64_t{-1});
        KTEST_EXPECT(is_null(uproc->pagetable()));
        KTEST_EXPECT_EQ(uproc->thread_count(), size_t{0});

        uproc.reset();
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
    }

    [[= ktest::test]] static void process_reclamation_and_detached_exit() {
        const size_t baseline_procs = proc::user_process_count();

        // 1. An unstarted `Created` user process is not registered in
        //    `ProcessManager`; calling `terminate()` transitions it to `Exited`
        //    and reclaims its pagetable and user mappings before dropping the handle.
        {
            const uint32_t dummy_prog[] = {
                rv_addi(A0, X0, 0),
                rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::EXIT_GROUP)),
                RV_ECALL,
            };
            vm::UniquePageTable pt = make_simple_user_pagetable(dummy_prog);
            KTEST_ASSERT(static_cast<bool>(pt));

            proc::ProcessHandle empty_proc = proc::Process::create(std::move(pt));
            KTEST_EXPECT_EQ(empty_proc->state(), proc::ProcessState::Created);
            KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
            KTEST_EXPECT(!empty_proc->try_status().has_value());
            empty_proc->terminate(-1);
            KTEST_EXPECT_EQ(empty_proc->state(), proc::ProcessState::Exited);
            KTEST_EXPECT(is_null(empty_proc->pagetable()));
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 2. Shared ProcessHandle copies keep the lightweight process stub alive
        //    until the final handle drops, while the thread's kstack slot, user
        //    pagetable, and ProcessManager entry are reclaimed immediately on exit.
        {
            const uint32_t prog[] = {
                rv_addi(A0, X0, 7),
                rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::EXIT_GROUP)),
                RV_ECALL,
            };
            vm::UniquePageTable pt = make_simple_user_pagetable(prog);
            KTEST_ASSERT(static_cast<bool>(pt));

            proc::ProcessHandle h1 = proc::Process::create(std::move(pt));
            proc::ProcessHandle h2 = h1;
            Vaddr saved_kstack{};
            {
                IntrGuard intr_guard{};
                const proc::Tid tid = h1->start(TEST_CODE_VA, vm::u::STACK_TOP);
                KTEST_ASSERT(h1->with_thread(tid, [&](const proc::Thread& t) noexcept {
                    saved_kstack = t.kstack().base();
                }));
            }

            const proc::exit_status st1 = h1->wait();
            KTEST_EXPECT_EQ(st1.code, int64_t{7});
            KTEST_EXPECT_EQ(st1.fault_cause, uint64_t{0});
            KTEST_EXPECT(is_null(h1->pagetable()));
            KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);
            KTEST_EXPECT(!proc::find(h1->pid()));

            // The exited thread's kstack slot must already be at the top of the
            // LIFO free list right after wait() returns.
            const vm::k::UniqueStack reused = vm::k::alloc_stack();
            KTEST_ASSERT(static_cast<bool>(reused));
            KTEST_EXPECT_EQ(reused.get(), saved_kstack);

            h1.reset();
            KTEST_EXPECT_EQ(h2->ref_count(), uint64_t{1});

            const proc::exit_status st2 = h2->wait();
            KTEST_EXPECT_EQ(st2.code, int64_t{7});
            KTEST_EXPECT_EQ(st2.fault_cause, uint64_t{0});
        }
        KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs);

        // 3. A detached user process (handle released before running, matching the
        //    `/sbin/init` spawn path in kmain) auto-reclaims both its thread and
        //    process object on exit without leaving a zombie behind.
        {
            const uint32_t prog[] = {
                rv_addi(A0, X0, 0),
                rv_addi(A7, X0, static_cast<int32_t>(uapi::sys::EXIT_GROUP)),
                RV_ECALL,
            };
            vm::UniquePageTable pt = make_simple_user_pagetable(prog);
            KTEST_ASSERT(static_cast<bool>(pt));

            proc::ProcessHandle detached = proc::Process::create(std::move(pt));
            Vaddr saved_kstack{};
            {
                IntrGuard intr_guard{};
                const proc::Tid tid = detached->start(TEST_CODE_VA, vm::u::STACK_TOP);
                KTEST_ASSERT(detached->with_thread(tid, [&](const proc::Thread& t) noexcept {
                    saved_kstack = t.kstack().base();
                }));
                detached.reset();
                KTEST_EXPECT_EQ(proc::user_process_count(), baseline_procs + 1);
            }

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::user_process_count() == baseline_procs; }));

            const vm::k::UniqueStack reused = vm::k::alloc_stack();
            KTEST_ASSERT(static_cast<bool>(reused));
            KTEST_EXPECT_EQ(reused.get(), saved_kstack);
        }

        // 4. A kernel thread that returns from its entry function retires through
        //    kernel_thread_trampoline and immediately recycles its kstack slot.
        {
            const size_t kthreads_before = proc::kernel_proc()->thread_count();
            proc::Thread* const kt =
                proc::kernel_proc()->create_kernel_thread(&kthread_self_exit_fn);
            const Vaddr saved_kstack = kt->kstack().base();
            KTEST_EXPECT_EQ(proc::kernel_proc()->thread_count(), kthreads_before + 1);

            sched::enqueue(kt);
            g_kthread_ran.acquire();

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::kernel_proc()->thread_count() == kthreads_before; }));

            const vm::k::UniqueStack reused = vm::k::alloc_stack();
            KTEST_ASSERT(static_cast<bool>(reused));
            KTEST_EXPECT_EQ(reused.get(), saved_kstack);
        }
    }

    [[= ktest::test]] static void wait_interrupted_by_kill() {
        const size_t baseline_procs = proc::user_process_count();

        KTEST_ASSERT_OK_INTO(proc::ProcessHandle spin, proc::spawn_user_program("/tests/spin"));
        const proc::Pid spin_pid = spin->pid();

        vm::UniquePageTable pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(pt));
        phymem::UniquePage code_pa = phymem::alloc();
        phymem::UniquePage data_pa = phymem::alloc();
        phymem::UniquePage stack_pa = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(code_pa) && static_cast<bool>(data_pa) &&
                     static_cast<bool>(stack_pa));

        auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
        auto* const data_dst = to_pointer<char>(vm::k::p2v(data_pa.get()));
        memset(code_dst, 0, riscv::PGSIZE);
        memset(data_dst, 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);
        memcpy(data_dst, &spin_pid, sizeof(spin_pid));

        // U-mode waiter: h = OPEN_PROCESS(spin_pid); WAIT(h, nullptr); EXIT_GROUP(0).
        ProgBuilder p{code_dst};
        p.emit(rv_auipc(S1, 0x10));
        p.emit(rv_ld(A0, S1, 0));
        p.syscall(uapi::sys::OPEN_PROCESS);
        p.fail_if_lt(A0, 0, 201);
        p.li_small(A1, 0);
        p.syscall(uapi::sys::WAIT);
        p.li_small(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);

        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                TEST_STACK_PAGE_VA,
                                std::move(stack_pa),
                                riscv::PTE_R | riscv::PTE_W));
        riscv::fence_i();

        proc::ProcessHandle waiter = proc::Process::create(std::move(pt), "waiter");
        const proc::Tid tid = waiter->start(TEST_CODE_VA, vm::u::STACK_TOP);

        KTEST_ASSERT(ktest::wait_with_yield([&]() noexcept {
            bool blocked = false;
            (void)waiter->with_thread(tid, [&](const proc::Thread& t) noexcept {
                blocked = (t.state() == proc::ThreadState::BlockedInterruptible);
            });
            return blocked;
        }));

        waiter->terminate(-9);
        const proc::exit_status wst = waiter->wait();
        KTEST_EXPECT_EQ(wst.code, int64_t{-9});
        KTEST_EXPECT_EQ(wst.fault_cause, uint64_t{0});
        KTEST_EXPECT(is_null(waiter->pagetable()));
        KTEST_EXPECT_EQ(waiter->thread_count(), size_t{0});
        waiter.reset();

        // Killing the waiter must leave the target `spin` alive until explicitly killed.
        KTEST_EXPECT_EQ(spin->state(), proc::ProcessState::Alive);
        spin->terminate(-9);
        const proc::exit_status sst = spin->wait();
        KTEST_EXPECT_EQ(sst.code, int64_t{-9});
        spin.reset();

        KTEST_ASSERT(ktest::wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == baseline_procs; }));
    }

    [[= ktest::test]] static void read_interrupted_by_kill() {
        const size_t baseline_procs = proc::user_process_count();

        vm::UniquePageTable pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(pt));
        phymem::UniquePage code_pa = phymem::alloc();
        phymem::UniquePage data_pa = phymem::alloc();
        phymem::UniquePage stack_pa = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(code_pa) && static_cast<bool>(data_pa) &&
                     static_cast<bool>(stack_pa));

        auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
        memset(code_dst, 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(data_pa.get())), 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);

        ProgBuilder p{code_dst};
        p.emit(rv_auipc(S1, 0x10));
        p.li_small(A0, static_cast<int32_t>(uapi::STDIN_FD));
        p.mv(A1, S1);
        p.li_small(A2, 1);
        p.syscall(uapi::sys::READ);
        p.li_small(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);

        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                TEST_STACK_PAGE_VA,
                                std::move(stack_pa),
                                riscv::PTE_R | riscv::PTE_W));
        riscv::fence_i();

        KTEST_ASSERT_OK_INTO(auto stdio_fds, proc::make_console_stdio_fds());
        proc::ProcessHandle reader =
            proc::Process::create(std::move(pt), "reader", std::move(stdio_fds));
        const proc::Tid tid = reader->start(TEST_CODE_VA, vm::u::STACK_TOP);

        KTEST_ASSERT(ktest::wait_with_yield([&]() noexcept {
            bool blocked = false;
            (void)reader->with_thread(tid, [&](const proc::Thread& t) noexcept {
                blocked = (t.state() == proc::ThreadState::BlockedInterruptible);
            });
            return blocked;
        }));

        reader->terminate(-15);
        const proc::exit_status st = reader->wait();
        KTEST_EXPECT_EQ(st.code, int64_t{-15});
        KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
        KTEST_EXPECT(is_null(reader->pagetable()));
        KTEST_EXPECT_EQ(reader->thread_count(), size_t{0});
        reader.reset();

        KTEST_ASSERT(ktest::wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == baseline_procs; }));
    }

    [[= ktest::test]] static void multithread_exit_group_wakes_blocked_read() {
        const size_t baseline_procs = proc::user_process_count();

        vm::UniquePageTable pt = vm::create_process_pagetable();
        KTEST_ASSERT(static_cast<bool>(pt));
        phymem::UniquePage code_pa = phymem::alloc();
        phymem::UniquePage data_pa = phymem::alloc();
        phymem::UniquePage stack1_pa = phymem::alloc();
        phymem::UniquePage stack2_pa = phymem::alloc();
        KTEST_ASSERT(static_cast<bool>(code_pa) && static_cast<bool>(data_pa) &&
                     static_cast<bool>(stack1_pa) && static_cast<bool>(stack2_pa));

        constexpr int32_t EXIT_OFF = 0x400;
        constexpr Vaddr STACK2_PAGE_VA = vm::u::STACK_TOP - 3 * riscv::PGSIZE;
        constexpr Vaddr STACK2_TOP_VA = STACK2_PAGE_VA + riscv::PGSIZE;

        auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
        memset(code_dst, 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(data_pa.get())), 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(stack1_pa.get())), 0, riscv::PGSIZE);
        memset(to_pointer<void>(vm::k::p2v(stack2_pa.get())), 0, riscv::PGSIZE);

        ProgBuilder reader_prog{code_dst};
        reader_prog.emit(rv_auipc(S1, 0x10));
        reader_prog.li_small(A0, static_cast<int32_t>(uapi::STDIN_FD));
        reader_prog.mv(A1, S1);
        reader_prog.li_small(A2, 1);
        reader_prog.syscall(uapi::sys::READ);
        reader_prog.li_small(A0, 1);
        reader_prog.syscall(uapi::sys::EXIT_GROUP);

        ProgBuilder exiter_prog{code_dst + (EXIT_OFF / 4)};
        exiter_prog.li_small(A0, 77);
        exiter_prog.syscall(uapi::sys::EXIT_GROUP);

        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
        KTEST_ASSERT(
            vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                TEST_STACK_PAGE_VA,
                                std::move(stack1_pa),
                                riscv::PTE_R | riscv::PTE_W));
        KTEST_ASSERT(vm::u::map(pt.get(),
                                STACK2_PAGE_VA,
                                std::move(stack2_pa),
                                riscv::PTE_R | riscv::PTE_W));
        riscv::fence_i();

        KTEST_ASSERT_OK_INTO(auto stdio_fds, proc::make_console_stdio_fds());
        proc::ProcessHandle uproc =
            proc::Process::create(std::move(pt), "mt_read_exit", std::move(stdio_fds));
        const proc::Tid t1 = uproc->start(TEST_CODE_VA, vm::u::STACK_TOP);

        KTEST_ASSERT(ktest::wait_with_yield([&]() noexcept {
            bool blocked = false;
            (void)uproc->with_thread(t1, [&](const proc::Thread& t) noexcept {
                blocked = (t.state() == proc::ThreadState::BlockedInterruptible);
            });
            return blocked;
        }));

        const std::optional<proc::Tid> t2 =
            uproc->spawn_user_thread(TEST_CODE_VA + EXIT_OFF, STACK2_TOP_VA);
        KTEST_ASSERT_OK(t2);

        const proc::exit_status st = uproc->wait();
        KTEST_EXPECT_EQ(st.code, int64_t{77});
        KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
        KTEST_EXPECT(is_null(uproc->pagetable()));
        KTEST_EXPECT_EQ(uproc->thread_count(), size_t{0});
        uproc.reset();

        KTEST_ASSERT(ktest::wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == baseline_procs; }));
    }

    [[ = ktest::smp, = ktest::min_harts{2} ]] void smp_cross_hart_kill_blocked_wait() {
        const uint64_t self = cpuid();

        proc::ProcessHandle spin_holder{};
        proc::ProcessHandle waiter_holder{};
        size_t baseline = 0;

        if(self == 0) {
            baseline = proc::user_process_count();
            this->smp_kill_waiter_pid = proc::KERNEL_PID;
            this->smp_waiter_ready.store(false, std::memory_order_release);

            KTEST_ASSERT_OK_INTO(auto spin_res, proc::spawn_user_program("/tests/spin"));
            spin_holder = std::move(spin_res);
            const proc::Pid spin_pid = spin_holder->pid();

            vm::UniquePageTable pt = vm::create_process_pagetable();
            KTEST_ASSERT(static_cast<bool>(pt));
            phymem::UniquePage code_pa = phymem::alloc();
            phymem::UniquePage data_pa = phymem::alloc();
            phymem::UniquePage stack_pa = phymem::alloc();
            KTEST_ASSERT(static_cast<bool>(code_pa) && static_cast<bool>(data_pa) &&
                         static_cast<bool>(stack_pa));

            auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
            auto* const data_dst = to_pointer<char>(vm::k::p2v(data_pa.get()));
            memset(code_dst, 0, riscv::PGSIZE);
            memset(data_dst, 0, riscv::PGSIZE);
            memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);
            memcpy(data_dst, &spin_pid, sizeof(spin_pid));

            ProgBuilder p{code_dst};
            p.emit(rv_auipc(S1, 0x10));
            p.emit(rv_ld(A0, S1, 0));
            p.syscall(uapi::sys::OPEN_PROCESS);
            p.fail_if_lt(A0, 0, 211);
            p.li_small(A1, 0);
            p.syscall(uapi::sys::WAIT);
            p.li_small(A0, 0);
            p.syscall(uapi::sys::EXIT_GROUP);

            KTEST_ASSERT(vm::u::map(pt.get(),
                                    TEST_CODE_VA,
                                    std::move(code_pa),
                                    riscv::PTE_R | riscv::PTE_X));
            KTEST_ASSERT(vm::u::map(pt.get(),
                                    TEST_DATA_VA,
                                    std::move(data_pa),
                                    riscv::PTE_R | riscv::PTE_W));
            KTEST_ASSERT(vm::u::map(pt.get(),
                                    TEST_STACK_PAGE_VA,
                                    std::move(stack_pa),
                                    riscv::PTE_R | riscv::PTE_W));
            riscv::fence_i();

            waiter_holder = proc::Process::create(std::move(pt), "smp_waiter");
            const proc::Tid tid = waiter_holder->start(TEST_CODE_VA, vm::u::STACK_TOP);

            KTEST_ASSERT(ktest::wait_with_yield([&]() noexcept {
                bool blocked = false;
                (void)waiter_holder->with_thread(tid, [&](const proc::Thread& t) noexcept {
                    blocked = (t.state() == proc::ThreadState::BlockedInterruptible);
                });
                return blocked;
            }));

            this->smp_kill_waiter_pid = waiter_holder->pid();
            this->smp_waiter_ready.store(true, std::memory_order_release);
        }

        KTEST_BARRIER();

        if(self == 1) {
            while(!this->smp_waiter_ready.load(std::memory_order_acquire)) {}
            proc::ProcessHandle target = proc::find(this->smp_kill_waiter_pid);
            KTEST_ASSERT(static_cast<bool>(target));
            target->terminate(-11);
        }

        if(self == 0) {
            const proc::exit_status wst = waiter_holder->wait();
            KTEST_EXPECT_EQ(wst.code, int64_t{-11});
            KTEST_EXPECT_EQ(wst.fault_cause, uint64_t{0});
            waiter_holder.reset();

            KTEST_EXPECT_EQ(spin_holder->state(), proc::ProcessState::Alive);
            spin_holder->terminate(-9);
            const proc::exit_status sst = spin_holder->wait();
            KTEST_EXPECT_EQ(sst.code, int64_t{-9});
            spin_holder.reset();

            KTEST_ASSERT(ktest::wait_with_yield(
                [&]() noexcept { return proc::user_process_count() == baseline; }));
        }

        KTEST_BARRIER();
    }

    [[= ktest::smp]] void smp_concurrent_fs_spawn() {
        if(cpuid() == 0) {
            this->smp_fs_spawn_baseline = proc::user_process_count();
        }
        KTEST_BARRIER();

        for(int round = 0; round < 3; ++round) {
            KTEST_ASSERT_OK_INTO(auto toolbox, proc::spawn_user_program("/bin/toolbox"));
            const proc::exit_status st = toolbox->wait();
            KTEST_EXPECT_EQ(st.code, int64_t{0});
            KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
        }

        KTEST_BARRIER();
        if(cpuid() == 0) {
            KTEST_ASSERT(ktest::wait_with_yield([&]() noexcept {
                return proc::user_process_count() == this->smp_fs_spawn_baseline;
            }));
        }
        KTEST_BARRIER();
    }
};

static_assert(sizeof(UserSuite) <= 2048);
KTEST_SUITE(UserSuite);

}  // namespace
