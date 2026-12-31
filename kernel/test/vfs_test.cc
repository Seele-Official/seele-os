#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <string.h>

#include "arch/hart.h"
#include "arch/riscv.h"
#include "concurrency/intr_guard.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "fs/vfs.h"
#include "mm/addr.h"
#include "mm/kalloc.h"
#include "mm/vm.h"
#include "platform/platform.h"
#include "proc/exec.h"
#include "proc/process.h"
#include "proc/process_manager.h"
#include "sched/schedule.h"
#include "test/ktest.h"
#include "uapi/syscall.h"
#include "util/unique_ptr.h"

namespace {

constexpr uint32_t rv_addi(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (0u << 12) | (rd << 7) |
           0x13u;
}

constexpr uint32_t rv_andi(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (7u << 12) | (rd << 7) |
           0x13u;
}

constexpr uint32_t rv_add(uint32_t rd, uint32_t rs1, uint32_t rs2) noexcept {
    return (0u << 25) | (rs2 << 20) | (rs1 << 15) | (0u << 12) | (rd << 7) | 0x33u;
}

constexpr uint32_t rv_lui(uint32_t rd, uint32_t imm20) noexcept {
    return (imm20 << 12) | (rd << 7) | 0x37u;
}

constexpr uint32_t rv_auipc(uint32_t rd, uint32_t imm20) noexcept {
    return (imm20 << 12) | (rd << 7) | 0x17u;
}

constexpr uint32_t rv_lw(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (2u << 12) | (rd << 7) |
           0x03u;
}

constexpr uint32_t rv_ld(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (3u << 12) | (rd << 7) |
           0x03u;
}

constexpr uint32_t rv_lbu(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (4u << 12) | (rd << 7) |
           0x03u;
}

constexpr uint32_t rv_branch(uint32_t funct3, uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    const uint32_t u = static_cast<uint32_t>(offset);
    const uint32_t imm12 = (u >> 12) & 0x1u;
    const uint32_t imm10_5 = (u >> 5) & 0x3fu;
    const uint32_t imm4_1 = (u >> 1) & 0xfu;
    const uint32_t imm11 = (u >> 11) & 0x1u;
    return (imm12 << 31) | (imm10_5 << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) |
           (imm4_1 << 8) | (imm11 << 7) | 0x63u;
}

constexpr uint32_t rv_beq(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(0u, rs1, rs2, offset);
}

constexpr uint32_t rv_bne(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(1u, rs1, rs2, offset);
}

constexpr uint32_t rv_blt(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(4u, rs1, rs2, offset);
}

constexpr uint32_t rv_bge(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(5u, rs1, rs2, offset);
}

constexpr uint32_t rv_jal(uint32_t rd, int32_t offset) noexcept {
    const uint32_t u = static_cast<uint32_t>(offset);
    const uint32_t imm20 = (u >> 20) & 0x1u;
    const uint32_t imm10_1 = (u >> 1) & 0x3ffu;
    const uint32_t imm11 = (u >> 11) & 0x1u;
    const uint32_t imm19_12 = (u >> 12) & 0xffu;
    return (imm20 << 31) | (imm10_1 << 21) | (imm11 << 20) | (imm19_12 << 12) | (rd << 7) | 0x6fu;
}

constexpr uint32_t RV_ECALL = 0x00000073u;

constexpr uint32_t X0 = 0;
constexpr uint32_t T0 = 5;
constexpr uint32_t T1 = 6;
constexpr uint32_t T2 = 7;
constexpr uint32_t S1 = 9;
constexpr uint32_t A0 = 10;
constexpr uint32_t A1 = 11;
constexpr uint32_t A2 = 12;
constexpr uint32_t A3 = 13;
constexpr uint32_t A7 = 17;
constexpr uint32_t S2 = 18;
constexpr uint32_t S3 = 19;
constexpr uint32_t S4 = 20;
constexpr uint32_t S5 = 21;
constexpr uint32_t S6 = 22;
constexpr uint32_t T3 = 28;
constexpr uint32_t T4 = 29;

constexpr Vaddr TEST_CODE_VA = vm::u::BASE + 0x10000;
constexpr Vaddr TEST_DATA_VA = vm::u::BASE + 0x20000;
constexpr Vaddr TEST_STACK_PAGE_VA = vm::u::STACK_TOP - riscv::PGSIZE;

struct DataPool {
    char* base = nullptr;
    Vaddr user_base{};
    size_t cursor = 0;

    [[nodiscard]] int32_t alloc_bytes(size_t size, size_t align = 8) noexcept {
        const size_t aligned = (this->cursor + align - 1) & ~(align - 1);
        if(aligned + size > riscv::PGSIZE) {
            return -1;
        }
        memset(this->base + aligned, 0, size);
        this->cursor = aligned + size;
        return static_cast<int32_t>(aligned);
    }

    [[nodiscard]] int32_t add_str(std::string_view sv) noexcept {
        const int32_t off = alloc_bytes(sv.size() + 1, 1);
        if(off >= 0 && !sv.empty()) {
            memcpy(this->base + off, sv.data(), sv.size());
        }
        return off;
    }

    template <typename T>
    [[nodiscard]] int32_t add_struct(const T& val) noexcept {
        const int32_t off = alloc_bytes(sizeof(T), alignof(T));
        if(off >= 0) {
            memcpy(this->base + off, &val, sizeof(T));
        }
        return off;
    }

    [[nodiscard]] uint64_t uva(int32_t off) const noexcept {
        return to_uint64(this->user_base) + static_cast<uint64_t>(off);
    }
};

struct ProgBuilder {
    uint32_t* buf = nullptr;
    size_t count = 0;

    void emit(uint32_t insn) noexcept {
        this->buf[this->count++] = insn;
    }

    void li32(uint32_t rd, int32_t val) noexcept {
        if(val >= -2048 && val <= 2047) {
            emit(rv_addi(rd, X0, val));
            return;
        }
        const uint32_t u = static_cast<uint32_t>(val);
        const uint32_t hi = (u + 0x800u) >> 12;
        const int32_t lo = static_cast<int32_t>(u - (hi << 12));
        emit(rv_lui(rd, hi & 0xfffffu));
        if(lo != 0) {
            emit(rv_addi(rd, rd, lo));
        }
    }

    void mv(uint32_t rd, uint32_t rs) noexcept {
        emit(rv_addi(rd, rs, 0));
    }

    void data_ptr(uint32_t rd, int32_t off) noexcept {
        if(off >= -2048 && off <= 2047) {
            emit(rv_addi(rd, S1, off));
        } else {
            li32(rd, off);
            emit(rv_add(rd, S1, rd));
        }
    }

    void syscall(uint64_t nr) noexcept {
        li32(A7, static_cast<int32_t>(nr));
        emit(RV_ECALL);
    }

    void fail_if_ne(uint32_t reg, int32_t expected, int32_t fail_code) noexcept {
        li32(T1, expected);
        emit(rv_beq(reg, T1, 16));
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
    }

    void fail_if_ne64_off(uint32_t reg, int32_t expected_off, int32_t fail_code) noexcept {
        data_ptr(T0, expected_off);
        emit(rv_ld(T1, T0, 0));
        emit(rv_beq(reg, T1, 16));
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
    }

    void fail_if_lt(uint32_t reg, int32_t min_val, int32_t fail_code) noexcept {
        li32(T1, min_val);
        emit(rv_bge(reg, T1, 16));
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
    }

    void fail_if_eq(uint32_t r1, uint32_t r2, int32_t fail_code) noexcept {
        emit(rv_bne(r1, r2, 16));
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
    }

    void fail_if_zero(uint32_t reg, int32_t fail_code) noexcept {
        emit(rv_bne(reg, X0, 16));
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
    }

    void expect_mem_eq(int32_t actual_off,
                       int32_t expected_off,
                       size_t len,
                       int32_t fail_code) noexcept {
        data_ptr(T0, actual_off);
        data_ptr(T1, expected_off);
        li32(T2, static_cast<int32_t>(len));
        const size_t loop_idx = this->count;
        const size_t beq_idx = this->count;
        emit(0);
        emit(rv_lbu(T3, T0, 0));
        emit(rv_lbu(T4, T1, 0));
        const size_t bne_idx = this->count;
        emit(0);
        emit(rv_addi(T0, T0, 1));
        emit(rv_addi(T1, T1, 1));
        emit(rv_addi(T2, T2, -1));
        const int32_t back = -static_cast<int32_t>((this->count - loop_idx) * 4);
        emit(rv_jal(X0, back));
        const size_t fail_idx = this->count;
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
        const size_t done_idx = this->count;
        this->buf[beq_idx] = rv_beq(T2, X0, static_cast<int32_t>((done_idx - beq_idx) * 4));
        this->buf[bne_idx] = rv_bne(T3, T4, static_cast<int32_t>((fail_idx - bne_idx) * 4));
    }
};

[[nodiscard]] uint64_t two_second_deadline() noexcept {
    const uint64_t hz = platform::info().timebase_frequency() != 0
                            ? platform::info().timebase_frequency()
                            : 10'000'000ull;
    return riscv::csrr(riscv::registers::time) + hz * 2;
}

template <typename Pred>
[[nodiscard]] bool wait_with_yield(Pred&& predicate) noexcept {
    const uint64_t deadline = two_second_deadline();
    while(!predicate()) {
        if(riscv::csrr(riscv::registers::time) >= deadline) {
            return false;
        }
        {
            IntrGuard intr_guard{};
            sched::yield();
        }
    }
    return true;
}

template <typename Fn>
void run_umode_prog(std::string_view proc_name, bool with_stdio, Fn&& build_fn) noexcept {
    const size_t baseline_procs = proc::user_process_count();

    vm::UniquePageTable pt = vm::create_process_pagetable();
    phymem::UniquePage code_pa = phymem::alloc();
    phymem::UniquePage data_pa = phymem::alloc();
    phymem::UniquePage stack_pa = phymem::alloc();
    KTEST_ASSERT(static_cast<bool>(pt) && static_cast<bool>(code_pa) &&
                 static_cast<bool>(data_pa) && static_cast<bool>(stack_pa));

    auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
    auto* const data_dst = to_pointer<char>(vm::k::p2v(data_pa.get()));
    memset(code_dst, 0, riscv::PGSIZE);
    memset(data_dst, 0, riscv::PGSIZE);
    memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);

    ProgBuilder p{code_dst};
    DataPool d{data_dst, TEST_DATA_VA};
    // Keep S1 = TEST_DATA_VA across the whole U-mode snippet.
    p.emit(rv_auipc(S1, 0x10));

    build_fn(p, d);

    KTEST_ASSERT(p.count * 4 <= riscv::PGSIZE);
    KTEST_ASSERT(d.cursor <= riscv::PGSIZE);

    KTEST_ASSERT(
        vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
    KTEST_ASSERT(
        vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
    KTEST_ASSERT(
        vm::u::map(pt.get(), TEST_STACK_PAGE_VA, std::move(stack_pa), riscv::PTE_R | riscv::PTE_W));
    riscv::fence_i();

    UniquePtr<proc::FdTable> fds{};
    if(with_stdio) {
        auto stdio_fds = proc::make_console_stdio_fds();
        KTEST_ASSERT(stdio_fds.has_value());
        fds = std::move(*stdio_fds);
    } else {
        fds = make_unique<proc::FdTable>();
    }
    proc::ProcessHandle uproc = proc::Process::create(std::move(pt), proc_name, std::move(fds));

    (void)uproc->start(TEST_CODE_VA, vm::u::STACK_TOP);

    const proc::exit_status st = uproc->wait();
    KTEST_EXPECT_EQ(st.code, int64_t{0});
    KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
    KTEST_EXPECT_EQ(uproc->fds().count(), size_t{0});
    KTEST_EXPECT(!uproc->ns());
    KTEST_EXPECT(!uproc->cwd());
    uproc.reset();

    KTEST_ASSERT(
        wait_with_yield([&]() noexcept { return proc::user_process_count() == baseline_procs; }));
}

}  // namespace

KTEST_CASE(vfs, file_and_dir_syscalls) {
    run_umode_prog("vfs_file_dir", false, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_root = d.add_str("/");
        const int32_t s_dir = d.add_str("/vtest");
        const int32_t s_sub = d.add_str("/vtest/sub");
        const int32_t s_cwd_exp = d.add_str("/vtest");
        const int32_t s_a = d.add_str("/vtest/a.txt");
        const int32_t s_a_rel = d.add_str("a.txt");
        const int32_t s_b = d.add_str("/vtest/b.txt");
        const int32_t s_sub_b = d.add_str("/vtest/sub/b.txt");
        const int32_t s_dotdot = d.add_str("..");
        const int32_t s_missing = d.add_str("/vtest/missing");
        const int32_t s_nul = d.alloc_bytes(6, 1);
        memcpy(d.base + s_nul, "/a\0b", 4);
        const int32_t s_long = d.alloc_bytes(uapi::PATH_MAX + 2, 1);
        memset(d.base + s_long, 'a', uapi::PATH_MAX + 1);
        d.base[s_long] = '/';

        const int32_t s_hello = d.add_str("hello world");
        const int32_t s_world = d.add_str("world");
        const int32_t s_there = d.add_str("THERE");
        const int32_t s_full2 = d.add_str("hello THERE");
        const int32_t s_xyz = d.add_str("XYZ");
        const int32_t s_xy = d.add_str("XY\0\0\0");

        const int32_t buf_cwd = d.alloc_bytes(64, 8);
        const int32_t buf_io = d.alloc_bytes(64, 8);
        const int32_t buf_stat = d.alloc_bytes(sizeof(uapi::stat_info), 8);
        const int32_t buf_dir = d.alloc_bytes(4 * sizeof(uapi::dir_entry), 8);

        // 1. getcwd errors & initial "/"
        p.li32(A0, 0);
        p.li32(A1, 0);
        p.syscall(uapi::sys::GETCWD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 1);

        p.data_ptr(A0, buf_cwd);
        p.li32(A1, 1);
        p.syscall(uapi::sys::GETCWD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::RANGE), 2);

        p.data_ptr(A0, buf_cwd);
        p.li32(A1, 64);
        p.syscall(uapi::sys::GETCWD);
        p.fail_if_ne(A0, 2, 3);
        p.expect_mem_eq(buf_cwd, s_root, 2, 4);

        // 2. mkdir, duplicate mkdir -> EXIST, chdir, getcwd
        p.data_ptr(A0, s_dir);
        p.li32(A1, 6);
        p.li32(A2, 07777);
        p.syscall(uapi::sys::MKDIR);
        p.fail_if_ne(A0, 0, 5);

        p.data_ptr(A0, s_dir);
        p.li32(A1, 6);
        p.li32(A2, uapi::MODE_DEFAULT_DIR);
        p.syscall(uapi::sys::MKDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::EXIST), 6);

        p.data_ptr(A0, s_sub);
        p.li32(A1, 10);
        p.li32(A2, uapi::MODE_DEFAULT_DIR);
        p.syscall(uapi::sys::MKDIR);
        p.fail_if_ne(A0, 0, 7);

        p.data_ptr(A0, s_dir);
        p.li32(A1, 6);
        p.syscall(uapi::sys::CHDIR);
        p.fail_if_ne(A0, 0, 8);

        p.data_ptr(A0, buf_cwd);
        p.li32(A1, 64);
        p.syscall(uapi::sys::GETCWD);
        p.fail_if_ne(A0, 7, 9);
        p.expect_mem_eq(buf_cwd, s_cwd_exp, 7, 10);

        p.data_ptr(A0, s_missing);
        p.li32(A1, 14);
        p.syscall(uapi::sys::CHDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOENT), 11);

        // 3. open validation errors
        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY | uapi::O_TRUNC));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 12);

        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_ACCMODE));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 13);

        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, 0x8000);
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 14);

        p.data_ptr(A0, s_nul);
        p.li32(A1, 4);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 15);

        p.data_ptr(A0, s_long);
        p.li32(A1, static_cast<int32_t>(uapi::PATH_MAX + 1));
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NAMETOOLONG), 16);

        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOENT), 17);

        // 4. O_CREAT | O_EXCL, duplicate -> EXIST, O_CREAT retry open
        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_EXCL));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 18);
        p.mv(S2, A0);

        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_EXCL));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::EXIST), 19);

        // chdir to regular file -> NOTDIR
        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.syscall(uapi::sys::CHDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOTDIR), 20);

        // 5. write, lseek (SET/CUR/END & errors), read, pread, pwrite
        p.mv(A0, S2);
        p.data_ptr(A1, s_hello);
        p.li32(A2, 11);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 11, 21);

        p.mv(A0, S2);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_SET));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, 6, 22);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 5);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 5, 23);
        p.expect_mem_eq(buf_io, s_world, 5, 24);

        p.mv(A0, S2);
        p.li32(A1, -5);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_END));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, 6, 25);

        p.mv(A0, S2);
        p.li32(A1, 2);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_CUR));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, 8, 26);

        p.mv(A0, S2);
        p.li32(A1, -1);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_SET));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 27);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, 99);
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 28);

        // pwrite/pread must preserve cursor (still 8).
        p.mv(A0, S2);
        p.data_ptr(A1, s_there);
        p.li32(A2, 5);
        p.li32(A3, 6);
        p.syscall(uapi::sys::PWRITE);
        p.fail_if_ne(A0, 5, 29);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_CUR));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, 8, 30);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 11);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, 11, 31);
        p.expect_mem_eq(buf_io, s_full2, 11, 32);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 1);
        p.li32(A3, -1);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 33);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 34);

        // 6. O_CREAT (existing) | O_TRUNC, O_APPEND, fstat, stat, ftruncate, truncate
        p.data_ptr(A0, s_a);
        p.li32(A1, 12);
        p.li32(A2, static_cast<int32_t>(uapi::O_WRONLY | uapi::O_CREAT | uapi::O_TRUNC));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 35);
        p.mv(S2, A0);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 36);

        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_APPEND));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 37);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, s_xyz);
        p.li32(A2, 3);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 3, 38);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_stat);
        p.syscall(uapi::sys::FSTAT);
        p.fail_if_ne(A0, 0, 39);
        p.data_ptr(T0, buf_stat);
        p.emit(rv_ld(T1, T0, 24));  // offsetof(stat_info, length)
        p.fail_if_ne(T1, 3, 40);

        p.mv(A0, S2);
        p.li32(A1, -1);
        p.syscall(uapi::sys::FTRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 41);

        p.mv(A0, S2);
        p.li32(A1, 2);
        p.syscall(uapi::sys::FTRUNCATE);
        p.fail_if_ne(A0, 0, 42);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 43);

        p.data_ptr(A0, s_a);
        p.li32(A1, 12);
        p.li32(A2, 5);
        p.syscall(uapi::sys::TRUNCATE);
        p.fail_if_ne(A0, 0, 44);

        p.data_ptr(A0, s_a);
        p.li32(A1, 12);
        p.data_ptr(A2, buf_stat);
        p.syscall(uapi::sys::STAT);
        p.fail_if_ne(A0, 0, 45);
        p.data_ptr(T0, buf_stat);
        p.emit(rv_ld(T1, T0, 24));
        p.fail_if_ne(T1, 5, 46);

        p.data_ptr(A0, s_a_rel);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 47);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 5);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 5, 48);
        p.expect_mem_eq(buf_io, s_xy, 5, 49);

        // ftruncate on O_RDONLY fd -> BADF, readdir on file -> NOTDIR
        p.mv(A0, S2);
        p.li32(A1, 0);
        p.syscall(uapi::sys::FTRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 50);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_dir);
        p.li32(A2, 2);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOTDIR), 51);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 52);

        // 7. rename (same-dir + cross-dir XDEV)
        p.data_ptr(A0, s_a);
        p.li32(A1, 12);
        p.data_ptr(A2, s_b);
        p.li32(A3, 12);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, 0, 53);

        p.data_ptr(A0, s_a);
        p.li32(A1, 12);
        p.data_ptr(A2, buf_stat);
        p.syscall(uapi::sys::STAT);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOENT), 54);

        p.data_ptr(A0, s_b);
        p.li32(A1, 12);
        p.data_ptr(A2, s_sub_b);
        p.li32(A3, 16);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::XDEV), 55);

        // 8. readdir on /vtest: accept either sorted (MemFs) or creation order (FatFs).
        const int32_t s_btxt = d.add_str("b.txt");
        const int32_t s_subname = d.add_str("sub");
        constexpr int32_t ENTRY_NAME_OFF = 40;
        constexpr int32_t ENTRY_SIZE = static_cast<int32_t>(sizeof(uapi::dir_entry));

        p.data_ptr(A0, s_dir);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 56);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_dir);
        p.li32(A2, 4);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, 2, 57);

        p.data_ptr(T0, buf_dir + ENTRY_NAME_OFF);
        p.emit(rv_lbu(T1, T0, 0));
        p.li32(T2, 'b');
        const size_t order_bne = p.count;
        p.emit(0);  // bne T1, T2, order_sub_first
        p.expect_mem_eq(buf_dir + ENTRY_NAME_OFF, s_btxt, 6, 58);
        p.expect_mem_eq(buf_dir + ENTRY_SIZE + ENTRY_NAME_OFF, s_subname, 4, 59);
        const size_t order_done_jal = p.count;
        p.emit(0);  // jal X0, order_done

        const size_t order_sub_first_idx = p.count;
        p.buf[order_bne] =
            rv_bne(T1, T2, static_cast<int32_t>((order_sub_first_idx - order_bne) * 4));
        p.expect_mem_eq(buf_dir + ENTRY_NAME_OFF, s_subname, 4, 58);
        p.expect_mem_eq(buf_dir + ENTRY_SIZE + ENTRY_NAME_OFF, s_btxt, 6, 59);

        const size_t order_done_idx = p.count;
        p.buf[order_done_jal] =
            rv_jal(X0, static_cast<int32_t>((order_done_idx - order_done_jal) * 4));

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 60);

        // 9. chdir("..") back to "/", remove non-empty dir -> NOTEMPTY, then clean up
        p.data_ptr(A0, s_dotdot);
        p.li32(A1, 2);
        p.syscall(uapi::sys::CHDIR);
        p.fail_if_ne(A0, 0, 61);

        p.data_ptr(A0, s_dir);
        p.li32(A1, 6);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOTEMPTY), 62);

        p.data_ptr(A0, s_b);
        p.li32(A1, 12);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 63);

        p.data_ptr(A0, s_sub);
        p.li32(A1, 10);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 64);

        p.data_ptr(A0, s_dir);
        p.li32(A1, 6);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 65);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });
}

KTEST_CASE(vfs, dev_streams_and_spipe) {
    run_umode_prog("vfs_streams", true, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_dev = d.add_str("/dev");
        const int32_t s_null = d.add_str("/dev/null");
        const int32_t s_zero = d.add_str("/dev/zero");
        const int32_t s_con = d.add_str("/dev/console");
        const int32_t s_dev_new = d.add_str("/dev/bad");
        const int32_t s_msg = d.add_str("stream-msg\n");
        const int32_t s_zeros = d.alloc_bytes(16, 1);

        const int32_t buf_io = d.alloc_bytes(32, 8);
        memset(d.base + buf_io, 0x5A, 32);
        const int32_t buf_stat = d.alloc_bytes(sizeof(uapi::stat_info), 8);
        const int32_t buf_dir = d.alloc_bytes(4 * sizeof(uapi::dir_entry), 8);

        // 1. Pre-attached STDOUT_FD is a stream and rejects lseek/pread/pwrite with SPIPE.
        p.li32(A0, uapi::STDOUT_FD);
        p.data_ptr(A1, buf_stat);
        p.syscall(uapi::sys::FSTAT);
        p.fail_if_ne(A0, 0, 1);
        p.data_ptr(T0, buf_stat);
        p.emit(rv_lbu(T1, T0, 12));  // offsetof(stat_info, id.type)
        p.emit(rv_andi(T1, T1, static_cast<int32_t>(uapi::QID_STREAM)));
        p.fail_if_zero(T1, 2);

        p.li32(A0, uapi::STDOUT_FD);
        p.li32(A1, 0);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_SET));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 3);

        p.li32(A0, uapi::STDIN_FD);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 4);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 4);

        p.li32(A0, uapi::STDOUT_FD);
        p.data_ptr(A1, s_msg);
        p.li32(A2, 4);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PWRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 5);

        // 2. /dev/null (open with O_CREAT | O_TRUNC succeeds; read=0, write=len, seek=SPIPE)
        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_TRUNC));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 6);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 16);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 0, 7);

        p.mv(A0, S2);
        p.data_ptr(A1, s_msg);
        p.li32(A2, 11);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 11, 8);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_CUR));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 9);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 10);

        // 3. /dev/zero (read=16 zero bytes, write=len, pread=SPIPE)
        p.data_ptr(A0, s_zero);
        p.li32(A1, 9);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 11);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 16);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 16, 12);
        p.expect_mem_eq(buf_io, s_zeros, 16, 13);

        p.mv(A0, S2);
        p.data_ptr(A1, s_msg);
        p.li32(A2, 10);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 10, 14);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 4);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 15);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 16);

        // 4. /dev/console open & write
        p.data_ptr(A0, s_con);
        p.li32(A1, 12);
        p.li32(A2, static_cast<int32_t>(uapi::O_WRONLY | uapi::O_APPEND));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 17);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, s_msg);
        p.li32(A2, 11);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 11, 18);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 19);

        // 5. /dev directory listing and ROFS errors
        p.data_ptr(A0, s_dev);
        p.li32(A1, 4);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 20);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_dir);
        p.li32(A2, 4);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, 3, 21);
        p.expect_mem_eq(buf_dir + 40, d.add_str("console"), 8, 22);
        p.expect_mem_eq(buf_dir + static_cast<int32_t>(sizeof(uapi::dir_entry)) + 40,
                        d.add_str("null"),
                        5,
                        23);
        p.expect_mem_eq(buf_dir + 2 * static_cast<int32_t>(sizeof(uapi::dir_entry)) + 40,
                        d.add_str("zero"),
                        5,
                        24);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 25);

        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ROFS), 26);

        p.data_ptr(A0, s_dev_new);
        p.li32(A1, 8);
        p.li32(A2, uapi::MODE_DEFAULT_DIR);
        p.syscall(uapi::sys::MKDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ROFS), 27);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });
}

KTEST_CASE(vfs, dup_and_dup2_syscalls) {
    run_umode_prog("vfs_dup", false, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_f1 = d.add_str("/dup_a.txt");
        const int32_t s_ephem = d.add_str("/dup_ephem.txt");
        const int32_t s_toolbox = d.add_str("/bin/toolbox");
        const int32_t s_abcd = d.add_str("abcd");
        const int32_t s_ab = d.add_str("ab");
        const int32_t s_cd = d.add_str("cd");
        const int32_t buf_io = d.alloc_bytes(16, 8);
        const int32_t buf_stat = d.alloc_bytes(sizeof(uapi::stat_info), 8);
        const int32_t buf_wait = d.alloc_bytes(sizeof(uapi::wait_status), 8);

        // 1. dup on OpenFile shares cursor; closing original leaves dup usable.
        p.data_ptr(A0, s_f1);
        p.li32(A1, 10);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_RMCLOSE));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, 0, 1);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, s_abcd);
        p.li32(A2, 4);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 4, 2);

        p.mv(A0, S2);
        p.syscall(uapi::sys::DUP);
        p.fail_if_ne(A0, 1, 3);
        p.mv(S3, A0);

        // Seeking via dup fd 1 repositions shared cursor for fd 0.
        p.mv(A0, S3);
        p.li32(A1, 0);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_SET));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, 0, 4);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 2);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 2, 5);
        p.expect_mem_eq(buf_io, s_ab, 2, 6);

        // Close fd 0; fd 1 continues reading from offset 2 -> "cd".
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 7);

        p.mv(A0, S3);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 2);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 2, 8);
        p.expect_mem_eq(buf_io, s_cd, 2, 9);

        // 2. dup2(fd, fd) is a no-op; dup2 onto an open O_RMCLOSE fd unlinks it.
        p.mv(A0, S3);
        p.mv(A1, S3);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, 1, 10);

        p.data_ptr(A0, s_ephem);
        p.li32(A1, 14);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_RMCLOSE));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_ne(A0, 0, 11);
        p.mv(S4, A0);

        // Replace fd 0 (ephem) with fd 1 -> ephem must unlink immediately.
        p.mv(A0, S3);
        p.mv(A1, S4);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, 0, 12);

        p.data_ptr(A0, s_ephem);
        p.li32(A1, 14);
        p.data_ptr(A2, buf_stat);
        p.syscall(uapi::sys::STAT);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOENT), 13);

        // 3. Invalid fd checks for dup / dup2.
        p.li32(A0, -1);
        p.syscall(uapi::sys::DUP);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 14);

        p.li32(A0, 30);
        p.syscall(uapi::sys::DUP);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 15);

        p.mv(A0, S3);
        p.li32(A1, -1);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 16);

        p.mv(A0, S3);
        p.li32(A1, 32);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 17);

        // 4. dup / dup2 on ProcessHandle. With the default argv (argc=1,
        //    argv[0]="/bin/toolbox") toolbox prints its help and exits 0.
        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 18);
        p.mv(S5, A0);

        p.mv(A0, S5);
        p.syscall(uapi::sys::DUP);
        p.fail_if_lt(A0, 0, 19);
        p.mv(S6, A0);

        p.mv(A0, S6);
        p.li32(A1, 10);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, 10, 20);

        p.mv(A0, S5);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 21);

        p.mv(A0, S6);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 22);

        p.li32(A0, 10);
        p.data_ptr(A1, buf_wait);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 23);
        p.data_ptr(T0, buf_wait);
        p.emit(rv_ld(T1, T0, 0));
        p.fail_if_ne(T1, 0, 24);

        p.li32(A0, 10);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 25);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });
}

KTEST_CASE(vfs, spawn_argv_and_fd_map) {
    // 1. Direct setup_initial_stack boundary tests (TOOBIG on argc and byte limits).
    {
        std::string_view too_many[uapi::MAX_ARGC + 1]{};
        for(auto& sv: too_many) {
            sv = "a";
        }
        KTEST_EXPECT_EQ(proc::setup_initial_stack(null_paddr(), too_many).error(),
                        uapi::err::TOOBIG);

        char big_arg[uapi::MAX_ARG_BYTES]{};
        memset(big_arg, 'x', sizeof(big_arg));
        const std::string_view big_slice{big_arg, sizeof(big_arg)};
        KTEST_EXPECT_EQ(proc::setup_initial_stack(null_paddr(), std::span{&big_slice, 1}).error(),
                        uapi::err::TOOBIG);

        auto prog = proc::create_user_program("/bin/toolbox");
        KTEST_ASSERT(prog.has_value());
        KTEST_EXPECT_EQ(proc::setup_initial_stack(*prog->process, too_many).error(),
                        uapi::err::TOOBIG);
        KTEST_EXPECT_EQ(proc::setup_initial_stack(*prog->process, std::span{&big_slice, 1}).error(),
                        uapi::err::TOOBIG);
    }

    // 2. U-mode sys_spawn tests: TOOBIG, BADF fd_map, toolbox ps stdout redirect + fd_map
    //    close, and /tests/spin custom argv + stdout redirect.
    run_umode_prog("vfs_spawn", true, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_toolbox = d.add_str("/bin/toolbox");
        const int32_t s_spin = d.add_str("/tests/spin");
        const int32_t s_ps_out = d.add_str("/ps_out.txt");
        const int32_t s_spin_out = d.add_str("/spin_out.txt");
        const int32_t s_arg0 = d.add_str("custom0");
        const int32_t s_arg1 = d.add_str("hello");
        const int32_t s_arg2 = d.add_str("world");
        const int32_t s_ps_applet = d.add_str("ps");
        const int32_t buf_wait = d.alloc_bytes(sizeof(uapi::wait_status), 8);
        const int32_t buf_read = d.alloc_bytes(256, 8);

        // Build argv[2] for `toolbox ps`.
        const uapi::str_slice ps_argv[2] = {
            {uapi::UserPtr<const char>{d.uva(s_toolbox)},   12},
            {uapi::UserPtr<const char>{d.uva(s_ps_applet)}, 2 },
        };
        const int32_t off_ps_argv = d.alloc_bytes(sizeof(ps_argv), 8);
        memcpy(d.base + off_ps_argv, ps_argv, sizeof(ps_argv));

        // Build argv[3] for spin.
        const uapi::str_slice spin_argv[3] = {
            {uapi::UserPtr<const char>{d.uva(s_arg0)}, 7},
            {uapi::UserPtr<const char>{d.uva(s_arg1)}, 5},
            {uapi::UserPtr<const char>{d.uva(s_arg2)}, 5},
        };
        const int32_t off_spin_argv = d.alloc_bytes(sizeof(spin_argv), 8);
        memcpy(d.base + off_spin_argv, spin_argv, sizeof(spin_argv));

        // Build oversize single str_slice for TOOBIG byte-limit check.
        const uapi::str_slice big_slice{uapi::UserPtr<const char>{d.uva(s_arg0)},
                                        uapi::MAX_ARG_BYTES};
        const int32_t off_big_slice = d.add_struct(big_slice);

        // opts: argc > MAX_ARGC -> TOOBIG
        const int32_t off_opts_many = d.add_struct(uapi::spawn_opts{
            .argv = uapi::UserPtr<const uapi::str_slice>{d.uva(off_spin_argv)},
            .argc = uapi::MAX_ARGC + 1,
            .fd_map = {},
            .fd_map_count = 0,
            .pid_out = {},
        });
        // opts: arg bytes >= MAX_ARG_BYTES -> TOOBIG
        const int32_t off_opts_big = d.add_struct(uapi::spawn_opts{
            .argv = uapi::UserPtr<const uapi::str_slice>{d.uva(off_big_slice)},
            .argc = 1,
            .fd_map = {},
            .fd_map_count = 0,
            .pid_out = {},
        });
        // opts: invalid parent_fd in fd_map -> BADF
        const int32_t off_bad_map = d.add_struct(uapi::spawn_fd_map{1, 29});
        const int32_t off_opts_bad_fd = d.add_struct(uapi::spawn_opts{
            .argv = {},
            .argc = 0,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_bad_map)},
            .fd_map_count = 1,
            .pid_out = {},
        });

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.data_ptr(A2, off_opts_many);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::TOOBIG), 1);

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.data_ptr(A2, off_opts_big);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::TOOBIG), 2);

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.data_ptr(A2, off_opts_bad_fd);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 3);

        // Open /ps_out.txt (S2) and spawn "/bin/toolbox ps" with STDOUT redirected to S2
        // and STDERR closed (-1).
        p.data_ptr(A0, s_ps_out);
        p.li32(A1, 11);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_TRUNC));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 4);
        p.mv(S2, A0);

        const int32_t off_ps_map = d.alloc_bytes(2 * sizeof(uapi::spawn_fd_map), 8);
        const uapi::spawn_fd_map ps_map[2] = {
            {uapi::STDOUT_FD, 3               },
            {uapi::STDERR_FD, uapi::INVALID_FD},
        };
        memcpy(d.base + off_ps_map, ps_map, sizeof(ps_map));
        const int32_t off_ps_opts = d.add_struct(uapi::spawn_opts{
            .argv = uapi::UserPtr<const uapi::str_slice>{d.uva(off_ps_argv)},
            .argc = 2,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_ps_map)},
            .fd_map_count = 2,
            .pid_out = {},
        });

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.data_ptr(A2, off_ps_opts);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 5);
        p.mv(S3, A0);

        p.mv(A0, S3);
        p.data_ptr(A1, buf_wait);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 6);
        p.mv(A0, S3);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 7);

        // Open /spin_out.txt (S4 = fd 4) and spawn "/tests/spin" with custom argv and fd_map.
        p.data_ptr(A0, s_spin_out);
        p.li32(A1, 13);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_TRUNC));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 8);
        p.mv(S4, A0);

        const int32_t off_spin_map = d.alloc_bytes(2 * sizeof(uapi::spawn_fd_map), 8);
        const uapi::spawn_fd_map spin_map[2] = {
            {uapi::STDOUT_FD, 4               },
            {uapi::STDERR_FD, uapi::INVALID_FD},
        };
        memcpy(d.base + off_spin_map, spin_map, sizeof(spin_map));
        const int32_t off_spin_opts = d.add_struct(uapi::spawn_opts{
            .argv = uapi::UserPtr<const uapi::str_slice>{d.uva(off_spin_argv)},
            .argc = 3,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_spin_map)},
            .fd_map_count = 2,
            .pid_out = {},
        });

        p.data_ptr(A0, s_spin);
        p.li32(A1, 11);
        p.data_ptr(A2, off_spin_opts);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 9);
        p.mv(S5, A0);

        // Yield-poll /spin_out.txt via pread until 4 '\n' lines have been written by spin.
        p.li32(S6, 50000);
        const size_t poll_loop_idx = p.count;
        p.mv(A0, S4);
        p.data_ptr(A1, buf_read);
        p.li32(A2, 255);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_lt(A0, 0, 10);

        // Count '\n' in buf_read[0..A0).
        p.data_ptr(T0, buf_read);
        p.mv(T1, A0);
        p.li32(T2, 0);  // newline count
        const size_t scan_idx = p.count;
        const size_t scan_done_beq = p.count;
        p.emit(0);  // beq T1, X0, scan_done
        p.emit(rv_lbu(T3, T0, 0));
        p.li32(T4, '\n');
        const size_t not_nl_bne = p.count;
        p.emit(0);  // bne T3, T4, not_nl
        p.emit(rv_addi(T2, T2, 1));
        const size_t not_nl_idx = p.count;
        p.emit(rv_addi(T0, T0, 1));
        p.emit(rv_addi(T1, T1, -1));
        p.emit(rv_jal(X0, -static_cast<int32_t>((p.count - scan_idx) * 4)));
        const size_t scan_done_idx = p.count;
        p.buf[scan_done_beq] =
            rv_beq(T1, X0, static_cast<int32_t>((scan_done_idx - scan_done_beq) * 4));
        p.buf[not_nl_bne] = rv_bne(T3, T4, static_cast<int32_t>((not_nl_idx - not_nl_bne) * 4));

        p.li32(T4, 4);
        const size_t enough_bge = p.count;
        p.emit(0);  // bge T2, T4, enough
        p.emit(rv_addi(S6, S6, -1));
        const size_t timeout_beq = p.count;
        p.emit(0);  // beq S6, X0, timeout
        p.syscall(uapi::sys::SCHED_YIELD);
        p.emit(rv_jal(X0, -static_cast<int32_t>((p.count - poll_loop_idx) * 4)));

        const size_t timeout_idx = p.count;
        p.buf[timeout_beq] = rv_beq(S6, X0, static_cast<int32_t>((timeout_idx - timeout_beq) * 4));
        p.li32(A0, 11);
        p.syscall(uapi::sys::EXIT_GROUP);

        const size_t enough_idx = p.count;
        p.buf[enough_bge] = rv_bge(T2, T4, static_cast<int32_t>((enough_idx - enough_bge) * 4));

        p.mv(A0, S5);
        p.li32(A1, -9);
        p.syscall(uapi::sys::KILL);
        p.fail_if_ne(A0, 0, 12);

        p.mv(A0, S5);
        p.data_ptr(A1, buf_wait);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 13);

        p.mv(A0, S5);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 14);
        p.mv(A0, S4);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 15);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 16);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });

    // Verify contents of /ps_out.txt and /spin_out.txt from the root namespace, then remove them.
    RefPtr<fs::Namespace> ns = fs::root_namespace();
    auto read_file_str = [&](std::string_view path) -> std::string_view {
        static char text_buf[512]{};
        auto f = ns->open(path, fs::OpenMode::Read);
        if(!f.has_value()) {
            return {};
        }
        auto n = (*f)->read(std::as_writable_bytes(std::span{text_buf, sizeof(text_buf) - 1}));
        if(!n.has_value()) {
            return {};
        }
        text_buf[*n] = '\0';
        return std::string_view{text_buf, *n};
    };

    const std::string_view ps_text = read_file_str("/ps_out.txt");
    KTEST_EXPECT(ps_text.find("PID") != std::string_view::npos);
    KTEST_EXPECT(ps_text.find("STATE") != std::string_view::npos);
    KTEST_EXPECT(ps_text.find("toolbox") != std::string_view::npos);

    const std::string_view spin_text = read_file_str("/spin_out.txt");
    KTEST_EXPECT(spin_text.find("[spin] argv[0]=custom0") != std::string_view::npos);
    KTEST_EXPECT(spin_text.find("[spin] argv[1]=hello") != std::string_view::npos);
    KTEST_EXPECT(spin_text.find("[spin] argv[2]=world") != std::string_view::npos);

    KTEST_EXPECT(ns->remove("/ps_out.txt").has_value());
    KTEST_EXPECT(ns->remove("/spin_out.txt").has_value());
}

KTEST_CASE(vfs, sync_exit_cleanup_rmclose) {
    RefPtr<fs::Namespace> ns = fs::root_namespace();
    KTEST_ASSERT(ns->mkdir("/rm_dir").has_value());

    run_umode_prog("vfs_rmclose_exit_group", false, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_dir = d.add_str("/rm_dir");
        const int32_t s_file = d.add_str("ephem");
        const int32_t s_data = d.add_str("cleanup");

        p.data_ptr(A0, s_dir);
        p.li32(A1, 7);
        p.syscall(uapi::sys::CHDIR);
        p.fail_if_ne(A0, 0, 1);

        p.data_ptr(A0, s_file);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_RMCLOSE));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 2);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, s_data);
        p.li32(A2, 7);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 7, 3);

        p.mv(A0, S2);
        p.syscall(uapi::sys::DUP);
        p.fail_if_lt(A0, 0, 4);

        // Intentionally leave both fds open and cwd on /rm_dir on EXIT_GROUP.
        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });

    // Immediately after wait() returns inside run_umode_prog(), O_RMCLOSE must already be unlinked.
    KTEST_EXPECT_EQ(ns->stat("/rm_dir/ephem").error(), uapi::err::NOENT);

    run_umode_prog("vfs_rmclose_thread_exit", false, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_file = d.add_str("/rm_dir/ephem2");

        p.data_ptr(A0, s_file);
        p.li32(A1, 14);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_RMCLOSE));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 1);

        // Last-thread per-thread EXIT() must also trigger synchronous O_RMCLOSE cleanup.
        p.syscall(uapi::sys::EXIT);
    });

    KTEST_EXPECT_EQ(ns->stat("/rm_dir/ephem2").error(), uapi::err::NOENT);
    KTEST_EXPECT(ns->remove("/rm_dir").has_value());
}

size_t g_smp_vfs_baseline = 0;

KTEST_SMP_CASE(vfs, smp_concurrent_vfs_and_exit_cleanup) {
    const uint64_t self = cpuid();
    if(self == 0) {
        g_smp_vfs_baseline = proc::user_process_count();
    }
    ktest::barrier();

    char dir_path[16] = "/smp_h0";
    dir_path[6] = static_cast<char>('0' + (self % 10));
    char file_path[24] = "/smp_h0/tmp";
    file_path[6] = dir_path[6];

    RefPtr<fs::Namespace> ns = fs::root_namespace();
    KTEST_ASSERT(ns->mkdir(dir_path).has_value());

    vm::UniquePageTable pt = vm::create_process_pagetable();
    phymem::UniquePage code_pa = phymem::alloc();
    phymem::UniquePage data_pa = phymem::alloc();
    phymem::UniquePage stack_pa = phymem::alloc();
    KTEST_ASSERT(static_cast<bool>(pt) && static_cast<bool>(code_pa) &&
                 static_cast<bool>(data_pa) && static_cast<bool>(stack_pa));

    auto* const code_dst = to_pointer<uint32_t>(vm::k::p2v(code_pa.get()));
    auto* const data_dst = to_pointer<char>(vm::k::p2v(data_pa.get()));
    memset(code_dst, 0, riscv::PGSIZE);
    memset(data_dst, 0, riscv::PGSIZE);
    memset(to_pointer<void>(vm::k::p2v(stack_pa.get())), 0, riscv::PGSIZE);

    ProgBuilder p{code_dst};
    DataPool d{data_dst, TEST_DATA_VA};
    p.emit(rv_auipc(S1, 0x10));

    const int32_t s_dir = d.add_str(dir_path);
    const int32_t s_tmp = d.add_str("tmp");
    const int32_t s_payload = d.add_str("smp-ok");
    const int32_t buf_stat = d.alloc_bytes(sizeof(uapi::stat_info), 8);
    const int32_t buf_read = d.alloc_bytes(16, 8);

    p.data_ptr(A0, s_dir);
    p.li32(A1, 7);
    p.syscall(uapi::sys::CHDIR);
    p.fail_if_ne(A0, 0, 1);

    p.data_ptr(A0, s_tmp);
    p.li32(A1, 3);
    p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_RMCLOSE));
    p.li32(A3, uapi::MODE_DEFAULT_FILE);
    p.syscall(uapi::sys::OPEN);
    p.fail_if_lt(A0, 0, 2);
    p.mv(S2, A0);

    p.mv(A0, S2);
    p.data_ptr(A1, s_payload);
    p.li32(A2, 6);
    p.syscall(uapi::sys::WRITE);
    p.fail_if_ne(A0, 6, 3);

    p.mv(A0, S2);
    p.li32(A1, 5);
    p.syscall(uapi::sys::DUP2);
    p.fail_if_ne(A0, 5, 4);

    p.li32(A0, 5);
    p.data_ptr(A1, buf_stat);
    p.syscall(uapi::sys::FSTAT);
    p.fail_if_ne(A0, 0, 5);

    p.li32(A0, 5);
    p.data_ptr(A1, buf_read);
    p.li32(A2, 6);
    p.li32(A3, 0);
    p.syscall(uapi::sys::PREAD);
    p.fail_if_ne(A0, 6, 6);
    p.expect_mem_eq(buf_read, s_payload, 6, 7);

    // Leave fd S2, fd 5, and cwd open on exit.
    p.li32(A0, 0);
    p.syscall(uapi::sys::EXIT_GROUP);

    KTEST_ASSERT(
        vm::u::map(pt.get(), TEST_CODE_VA, std::move(code_pa), riscv::PTE_R | riscv::PTE_X));
    KTEST_ASSERT(
        vm::u::map(pt.get(), TEST_DATA_VA, std::move(data_pa), riscv::PTE_R | riscv::PTE_W));
    KTEST_ASSERT(
        vm::u::map(pt.get(), TEST_STACK_PAGE_VA, std::move(stack_pa), riscv::PTE_R | riscv::PTE_W));
    riscv::fence_i();

    auto stdio_fds = proc::make_console_stdio_fds();
    KTEST_ASSERT(stdio_fds.has_value());
    proc::ProcessHandle uproc =
        proc::Process::create(std::move(pt), "smp_vfs", std::move(*stdio_fds));
    (void)uproc->start(TEST_CODE_VA, vm::u::STACK_TOP);

    const proc::exit_status st = uproc->wait();
    KTEST_EXPECT_EQ(st.code, int64_t{0});
    KTEST_EXPECT_EQ(st.fault_cause, uint64_t{0});
    KTEST_EXPECT_EQ(uproc->fds().count(), size_t{0});
    KTEST_EXPECT(!uproc->ns());
    KTEST_EXPECT(!uproc->cwd());
    KTEST_EXPECT_EQ(ns->stat(file_path).error(), uapi::err::NOENT);
    KTEST_EXPECT(ns->remove(dir_path).has_value());
    uproc.reset();

    ktest::barrier();
    if(self == 0) {
        KTEST_ASSERT(wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == g_smp_vfs_baseline; }));
    }
    ktest::barrier();
}

KTEST_CASE(vfs, lseek_overflow_and_nospc) {
    run_umode_prog("vfs_lseek_nospc", false, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_path = d.add_str("/edge_cap.txt");
        const int32_t s_data = d.add_str("abcd");
        const int32_t c_i64_max = d.add_struct(std::numeric_limits<int64_t>::max());
        const int32_t c_huge = d.add_struct(int64_t{1} << 60);

        p.data_ptr(A0, s_path);
        p.li32(A1, 13);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_RMCLOSE));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 1);
        p.mv(S2, A0);

        // Seek to INT64_MAX, then SEEK_CUR +1 -> INVAL, and SEEK_CUR 0 stays INT64_MAX.
        p.mv(A0, S2);
        p.data_ptr(T0, c_i64_max);
        p.emit(rv_ld(A1, T0, 0));
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_SET));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne64_off(A0, c_i64_max, 2);

        p.mv(A0, S2);
        p.li32(A1, 1);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_CUR));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 3);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, static_cast<int32_t>(uapi::SEEK_CUR));
        p.syscall(uapi::sys::LSEEK);
        p.fail_if_ne64_off(A0, c_i64_max, 4);

        // Huge truncate, ftruncate, and pwrite must return NOSPC cleanly.
        p.data_ptr(A0, s_path);
        p.li32(A1, 13);
        p.data_ptr(T0, c_huge);
        p.emit(rv_ld(A2, T0, 0));
        p.syscall(uapi::sys::TRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOSPC), 5);

        p.mv(A0, S2);
        p.data_ptr(T0, c_huge);
        p.emit(rv_ld(A1, T0, 0));
        p.syscall(uapi::sys::FTRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOSPC), 6);

        p.mv(A0, S2);
        p.data_ptr(A1, s_data);
        p.li32(A2, 4);
        p.data_ptr(T0, c_huge);
        p.emit(rv_ld(A3, T0, 0));
        p.syscall(uapi::sys::PWRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOSPC), 7);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });
}

KTEST_CASE(vfs, readdir_partial_fault_and_edge_cases) {
    RefPtr<fs::Namespace> ns = fs::root_namespace();
    KTEST_ASSERT(ns->mkdir("/rdir").has_value());
    for(const char* name:
        {"/rdir/f1", "/rdir/f2", "/rdir/f3", "/rdir/f4", "/rdir/f5", "/rdir/f6"}) {
        KTEST_ASSERT(ns->create(name, fs::OpenMode::Write, fs::Mode::DefaultFile).has_value());
    }

    run_umode_prog("vfs_readdir_edge", false, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_dir = d.add_str("/rdir");
        const int32_t s_f1 = d.add_str("/rdir/f1");
        const int32_t buf_ok = d.alloc_bytes(4 * sizeof(uapi::dir_entry), 8);
        // Place partial_off near end of TEST_DATA_VA so 4 entries fit in the mapped
        // page while entry 5 crosses into the unmapped guard page (TEST_DATA_VA + PGSIZE).
        constexpr int32_t PARTIAL_OFF =
            static_cast<int32_t>(riscv::PGSIZE - 4 * sizeof(uapi::dir_entry));
        KTEST_ASSERT(d.cursor <= static_cast<size_t>(PARTIAL_OFF));

        // 1. capacity == 0 checks BADF and NOTDIR before returning 0.
        p.li32(A0, 9);
        p.li32(A1, 0);
        p.li32(A2, 0);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 1);

        p.data_ptr(A0, s_f1);
        p.li32(A1, 8);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 2);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, 0);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOTDIR), 3);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 4);

        // 2. Open /rdir: capacity == 0 -> 0, buf == nullptr (cap=4) -> FAULT.
        p.data_ptr(A0, s_dir);
        p.li32(A1, 5);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 5);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, 0);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, 0, 6);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.li32(A2, 4);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::FAULT), 7);

        // 3. Partial mapping fault on batch 2: batch 1 returns 4, batch 2 faults ->
        //    returns 4 and leaves cursor at entry 4 ("f5").
        p.mv(A0, S2);
        p.data_ptr(A1, PARTIAL_OFF);
        p.li32(A2, 6);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, 4, 8);
        p.expect_mem_eq(PARTIAL_OFF + 40, d.add_str("f1"), 3, 9);
        p.expect_mem_eq(PARTIAL_OFF + 3 * static_cast<int32_t>(sizeof(uapi::dir_entry)) + 40,
                        d.add_str("f4"),
                        3,
                        10);

        // Remaining 2 entries ("f5", "f6") must still be readable.
        p.mv(A0, S2);
        p.data_ptr(A1, buf_ok);
        p.li32(A2, 4);
        p.syscall(uapi::sys::READDIR);
        p.fail_if_ne(A0, 2, 11);
        p.expect_mem_eq(buf_ok + 40, d.add_str("f5"), 3, 12);
        p.expect_mem_eq(buf_ok + static_cast<int32_t>(sizeof(uapi::dir_entry)) + 40,
                        d.add_str("f6"),
                        3,
                        13);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 14);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });

    for(const char* name:
        {"/rdir/f1", "/rdir/f2", "/rdir/f3", "/rdir/f4", "/rdir/f5", "/rdir/f6"}) {
        KTEST_EXPECT(ns->remove(name).has_value());
    }
    KTEST_EXPECT(ns->remove("/rdir").has_value());
}

KTEST_CASE(vfs, rename_open_truncate_zero_io_and_partial_write) {
    run_umode_prog("vfs_misc_edges", true, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_root = d.add_str("/");
        const int32_t s_f1 = d.add_str("/rn_f1");
        const int32_t s_f2 = d.add_str("/rn_f2");
        const int32_t s_d1 = d.add_str("/rn_d1");
        const int32_t s_d1_child = d.add_str("/rn_d1/child");
        const int32_t s_d2 = d.add_str("/rn_d2");
        const int32_t s_d2_child = d.add_str("/rn_d2/child");
        const int32_t s_null = d.add_str("/dev/null");
        const int32_t s_null2 = d.add_str("/dev/null2");
        const int32_t s_keep = d.add_str("keepme");
        const int32_t buf_io = d.alloc_bytes(16, 8);
        const int32_t buf_stat = d.alloc_bytes(sizeof(uapi::stat_info), 8);

        // Partial write staging region at the very end of TEST_DATA_VA [PGSIZE-512, PGSIZE).
        constexpr int32_t PARTIAL_WRITE_OFF = static_cast<int32_t>(riscv::PGSIZE - 512);
        KTEST_ASSERT(d.cursor <= static_cast<size_t>(PARTIAL_WRITE_OFF));
        memset(d.base + PARTIAL_WRITE_OFF, 'P', 512);

        // 1. Create /rn_f1 ("keepme"), /rn_f2, /rn_d1/child
        p.data_ptr(A0, s_f1);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_EXCL));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 1);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, s_keep);
        p.li32(A2, 6);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 6, 2);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 3);

        // O_CREAT without O_EXCL/O_TRUNC on existing /rn_f1 preserves "keepme".
        p.data_ptr(A0, s_f1);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 4);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 6);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, 6, 5);
        p.expect_mem_eq(buf_io, s_keep, 6, 6);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 7);

        p.data_ptr(A0, s_f2);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_WRONLY | uapi::O_CREAT));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 8);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 9);

        p.data_ptr(A0, s_d1);
        p.li32(A1, 6);
        p.li32(A2, uapi::MODE_DEFAULT_DIR);
        p.syscall(uapi::sys::MKDIR);
        p.fail_if_ne(A0, 0, 10);

        p.data_ptr(A0, s_d1_child);
        p.li32(A1, 12);
        p.li32(A2, static_cast<int32_t>(uapi::O_WRONLY | uapi::O_CREAT));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 11);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 12);

        // 2. sys_rename edge cases
        p.data_ptr(A0, s_root);
        p.li32(A1, 1);
        p.data_ptr(A2, s_f2);
        p.li32(A3, 6);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 13);

        p.data_ptr(A0, s_f1);
        p.li32(A1, 6);
        p.data_ptr(A2, s_f2);
        p.li32(A3, 6);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::EXIST), 14);

        p.data_ptr(A0, s_f1);
        p.li32(A1, 6);
        p.data_ptr(A2, s_f1);
        p.li32(A3, 6);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, 0, 15);

        p.data_ptr(A0, s_d1);
        p.li32(A1, 6);
        p.data_ptr(A2, s_d2);
        p.li32(A3, 6);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, 0, 16);

        p.data_ptr(A0, s_d2_child);
        p.li32(A1, 12);
        p.data_ptr(A2, buf_stat);
        p.syscall(uapi::sys::STAT);
        p.fail_if_ne(A0, 0, 17);

        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.data_ptr(A2, s_null2);
        p.li32(A3, 10);
        p.syscall(uapi::sys::RENAME);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ROFS), 18);

        // 3. truncate / ftruncate on /dev/null (ROFS) and dir (ISDIR)
        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.li32(A2, 0);
        p.syscall(uapi::sys::TRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ROFS), 19);

        p.data_ptr(A0, s_d2);
        p.li32(A1, 6);
        p.li32(A2, 0);
        p.syscall(uapi::sys::TRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ISDIR), 20);

        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 21);
        p.mv(S3, A0);

        p.mv(A0, S3);
        p.li32(A1, 0);
        p.syscall(uapi::sys::FTRUNCATE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ROFS), 22);

        // 4. 0-byte read/write/pread/pwrite validation
        p.data_ptr(A0, s_f1);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 23);
        p.mv(S2, A0);  // S2 = RO reg

        p.data_ptr(A0, s_f2);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_WRONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 24);
        p.mv(S4, A0);  // S4 = WO reg

        p.data_ptr(A0, s_d2);
        p.li32(A1, 6);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDONLY));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 25);
        p.mv(S5, A0);  // S5 = dir

        p.li32(A0, 29);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 26);

        p.mv(A0, S4);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 27);

        p.mv(A0, S5);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.syscall(uapi::sys::READ);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ISDIR), 28);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 29);

        p.mv(A0, S5);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 30);

        p.mv(A0, S4);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 31);

        p.mv(A0, S5);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ISDIR), 32);

        p.mv(A0, S3);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 33);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, -1);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 34);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PREAD);
        p.fail_if_ne(A0, 0, 35);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PWRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::BADF), 36);

        p.mv(A0, S3);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, 0);
        p.syscall(uapi::sys::PWRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::SPIPE), 37);

        p.mv(A0, S4);
        p.data_ptr(A1, buf_io);
        p.li32(A2, 0);
        p.li32(A3, -1);
        p.syscall(uapi::sys::PWRITE);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::INVAL), 38);

        // 5. Partial-fault sys_write: 512 bytes in mapped page + 64 bytes in guard page -> 512
        p.mv(A0, S4);
        p.data_ptr(A1, PARTIAL_WRITE_OFF);
        p.li32(A2, 576);
        p.syscall(uapi::sys::WRITE);
        p.fail_if_ne(A0, 512, 39);

        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.mv(A0, S3);
        p.syscall(uapi::sys::CLOSE);
        p.mv(A0, S4);
        p.syscall(uapi::sys::CLOSE);
        p.mv(A0, S5);
        p.syscall(uapi::sys::CLOSE);

        p.data_ptr(A0, s_f1);
        p.li32(A1, 6);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 40);
        p.data_ptr(A0, s_f2);
        p.li32(A1, 6);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 41);
        p.data_ptr(A0, s_d2_child);
        p.li32(A1, 12);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 42);
        p.data_ptr(A0, s_d2);
        p.li32(A1, 6);
        p.syscall(uapi::sys::REMOVE);
        p.fail_if_ne(A0, 0, 43);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });
}

KTEST_CASE(vfs, spawn_error_and_swap_matrix) {
    run_umode_prog("vfs_spawn_matrix", true, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_toolbox = d.add_str("/bin/toolbox");
        const int32_t s_swap = d.add_str("/swap_out.txt");
        const int32_t s_null = d.add_str("/dev/null");
        const int32_t s_ps_applet = d.add_str("ps");
        const int32_t buf_wait = d.alloc_bytes(sizeof(uapi::wait_status), 8);

        // Build argv[2] for `toolbox ps` (used by the fd-swap run below).
        const uapi::str_slice ps_argv[2] = {
            {uapi::UserPtr<const char>{d.uva(s_toolbox)},   12},
            {uapi::UserPtr<const char>{d.uva(s_ps_applet)}, 2 },
        };
        const int32_t off_ps_argv = d.alloc_bytes(sizeof(ps_argv), 8);
        memcpy(d.base + off_ps_argv, ps_argv, sizeof(ps_argv));

        const uapi::str_slice bad_slice{uapi::UserPtr<const char>{0x10000000ULL}, 4};
        const int32_t off_bad_slice = d.add_struct(bad_slice);

        // 1. opts error matrix: null argv, bad str_slice::ptr, fd_map_count > 64, null fd_map,
        //    invalid child_fd (-1 and 32).
        const int32_t off_null_argv = d.add_struct(uapi::spawn_opts{
            .argv = {},
            .argc = 1,
            .fd_map = {},
            .fd_map_count = 0,
            .pid_out = {},
        });
        const int32_t off_bad_slice_opts = d.add_struct(uapi::spawn_opts{
            .argv = uapi::UserPtr<const uapi::str_slice>{d.uva(off_bad_slice)},
            .argc = 1,
            .fd_map = {},
            .fd_map_count = 0,
            .pid_out = {},
        });
        const int32_t off_too_many_maps = d.add_struct(uapi::spawn_opts{
            .argv = {},
            .argc = 0,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_bad_slice)},
            .fd_map_count = 65,
            .pid_out = {},
        });
        const int32_t off_null_map = d.add_struct(uapi::spawn_opts{
            .argv = {},
            .argc = 0,
            .fd_map = {},
            .fd_map_count = 1,
            .pid_out = {},
        });
        const int32_t off_neg_child = d.add_struct(uapi::spawn_fd_map{-1, 0});
        const int32_t off_opts_neg_child = d.add_struct(uapi::spawn_opts{
            .argv = {},
            .argc = 0,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_neg_child)},
            .fd_map_count = 1,
            .pid_out = {},
        });
        const int32_t off_oob_child = d.add_struct(uapi::spawn_fd_map{32, 0});
        const int32_t off_opts_oob_child = d.add_struct(uapi::spawn_opts{
            .argv = {},
            .argc = 0,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_oob_child)},
            .fd_map_count = 1,
            .pid_out = {},
        });

        auto check_spawn_err = [&](int32_t opts_off, int64_t expected_err, int32_t code) {
            p.data_ptr(A0, s_toolbox);
            p.li32(A1, 12);
            p.data_ptr(A2, opts_off);
            p.syscall(uapi::sys::SPAWN);
            p.fail_if_ne(A0, static_cast<int32_t>(expected_err), code);
        };

        check_spawn_err(off_null_argv, uapi::err::FAULT, 1);
        check_spawn_err(off_bad_slice_opts, uapi::err::FAULT, 2);
        check_spawn_err(off_too_many_maps, uapi::err::INVAL, 3);
        check_spawn_err(off_null_map, uapi::err::FAULT, 4);
        check_spawn_err(off_opts_neg_child, uapi::err::BADF, 5);
        check_spawn_err(off_opts_oob_child, uapi::err::BADF, 6);

        // 2. fd_map swapping parent fds {0, 1}, {1, 0}:
        //    Put /swap_out.txt on fd 0 and /dev/null on fd 1, then swap for child
        //    "/bin/toolbox ps".
        p.data_ptr(A0, s_swap);
        p.li32(A1, 13);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR | uapi::O_CREAT | uapi::O_TRUNC));
        p.li32(A3, uapi::MODE_DEFAULT_FILE);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 7);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.li32(A1, 0);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, 0, 8);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 9);

        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.li32(A2, static_cast<int32_t>(uapi::O_RDWR));
        p.li32(A3, 0);
        p.syscall(uapi::sys::OPEN);
        p.fail_if_lt(A0, 0, 10);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.li32(A1, 1);
        p.syscall(uapi::sys::DUP2);
        p.fail_if_ne(A0, 1, 11);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 12);

        const int32_t off_swap_map = d.alloc_bytes(2 * sizeof(uapi::spawn_fd_map), 8);
        const uapi::spawn_fd_map swap_map[2] = {
            {0, 1},
            {1, 0},
        };
        memcpy(d.base + off_swap_map, swap_map, sizeof(swap_map));
        const int32_t off_swap_opts = d.add_struct(uapi::spawn_opts{
            .argv = uapi::UserPtr<const uapi::str_slice>{d.uva(off_ps_argv)},
            .argc = 2,
            .fd_map = uapi::UserPtr<const uapi::spawn_fd_map>{d.uva(off_swap_map)},
            .fd_map_count = 2,
            .pid_out = {},
        });

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.data_ptr(A2, off_swap_opts);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 13);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_wait);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 14);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 15);

        // 3. Fill FdTable to MAX_FDS and verify sys_spawn returns MFILE without
        //    leaving a leaked child process in ProcessManager.
        const size_t fill_loop = p.count;
        p.li32(A0, 0);
        p.syscall(uapi::sys::DUP);
        const size_t fill_done_blt = p.count;
        p.emit(0);  // blt A0, X0, fill_done
        p.emit(rv_jal(X0, -static_cast<int32_t>((p.count - fill_loop) * 4)));
        const size_t fill_done_idx = p.count;
        p.buf[fill_done_blt] =
            rv_blt(A0, X0, static_cast<int32_t>((fill_done_idx - fill_done_blt) * 4));
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::MFILE), 16);

        p.li32(A0, 0);
        p.li32(A1, 0);
        p.syscall(uapi::sys::PROC_LIST);
        p.mv(S3, A0);

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 12);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::MFILE), 17);

        p.li32(A0, 0);
        p.li32(A1, 0);
        p.syscall(uapi::sys::PROC_LIST);
        p.emit(rv_beq(A0, S3, 16));
        p.li32(A0, 18);
        p.syscall(uapi::sys::EXIT_GROUP);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });

    RefPtr<fs::Namespace> ns = fs::root_namespace();
    auto f = ns->open("/swap_out.txt", fs::OpenMode::Read);
    KTEST_ASSERT(f.has_value());
    char buf[256]{};
    auto n = (*f)->read(std::as_writable_bytes(std::span{buf, sizeof(buf) - 1}));
    KTEST_ASSERT(n.has_value());
    const std::string_view text{buf, *n};
    KTEST_EXPECT(text.find("PID") != std::string_view::npos);
    KTEST_EXPECT(text.find("STATE") != std::string_view::npos);
    f->reset();
    KTEST_EXPECT(ns->remove("/swap_out.txt").has_value());
}

std::atomic<bool> g_smp_spawn_done{false};
size_t g_smp_spawn_baseline = 0;

KTEST_SMP_CASE(vfs, smp_spawn_publish_visibility) {
    const uint64_t self = cpuid();
    if(self == 0) {
        g_smp_spawn_baseline = proc::user_process_count();
        g_smp_spawn_done.store(false, std::memory_order_release);
    }
    ktest::barrier();

    if(self == 0) {
        // Spawn a U-mode parent that spawns "/tests/spin" 8 times, kills, and waits.
        run_umode_prog("smp_spawner", true, [](ProgBuilder& p, DataPool& d) {
            const int32_t s_spin = d.add_str("/tests/spin");
            const int32_t buf_wait = d.alloc_bytes(sizeof(uapi::wait_status), 8);
            p.li32(S2, 8);
            const size_t loop_idx = p.count;

            p.data_ptr(A0, s_spin);
            p.li32(A1, 11);
            p.li32(A2, 0);
            p.syscall(uapi::sys::SPAWN);
            p.fail_if_lt(A0, 0, 1);
            p.mv(S3, A0);

            p.mv(A0, S3);
            p.li32(A1, -9);
            p.syscall(uapi::sys::KILL);
            p.fail_if_ne(A0, 0, 2);

            p.mv(A0, S3);
            p.data_ptr(A1, buf_wait);
            p.syscall(uapi::sys::WAIT);
            p.fail_if_ne(A0, 0, 3);

            p.mv(A0, S3);
            p.syscall(uapi::sys::CLOSE);
            p.fail_if_ne(A0, 0, 4);

            p.emit(rv_addi(S2, S2, -1));
            p.emit(rv_bne(S2, X0, -static_cast<int32_t>((p.count - loop_idx) * 4)));

            p.li32(A0, 0);
            p.syscall(uapi::sys::EXIT_GROUP);
        });
        g_smp_spawn_done.store(true, std::memory_order_release);
    } else {
        // Concurrently scan process table and verify any visible "spin" process
        // already has its 3 stdio fds installed upon creation.
        while(!g_smp_spawn_done.load(std::memory_order_acquire)) {
            proc::ProcessHandle found =
                proc::find_if([](const proc::Process& pr) noexcept { return pr.name() == "spin"; });
            if(found) {
                if(found->fds().count() != size_t{3}) {
                    KTEST_EXPECT(found->state() != proc::ProcessState::Alive);
                }
                found->terminate(-9);
            }
        }
    }

    ktest::barrier();
    if(self == 0) {
        KTEST_ASSERT(wait_with_yield(
            [&]() noexcept { return proc::user_process_count() == g_smp_spawn_baseline; }));
    }
    ktest::barrier();
}

KTEST_CASE(vfs, rootfs_fatfs_mounts_and_exec_paths) {
    RefPtr<fs::Namespace> ns = fs::root_namespace();

    // 1. Verify root FatFs layout: /sbin, /bin, /dev, /tmp, /tests and the userland
    //    executables placed under them.
    for(const std::string_view dir: {"/sbin", "/bin", "/dev", "/tmp", "/tests"}) {
        const auto st = ns->stat(dir);
        KTEST_ASSERT(st.has_value());
        KTEST_EXPECT(fs::is_dir(st->id));
    }

    for(const std::string_view path:
        {"/sbin/init", "/bin/sh", "/bin/toolbox", "/tests/mtdemo", "/tests/spin"}) {
        const auto st = ns->stat(path);
        KTEST_ASSERT(st.has_value());
        KTEST_EXPECT(!fs::is_dir(st->id));
        KTEST_EXPECT(st->length > 64);
    }

    // 2. Verify /tmp (MemFs) supports read/write/remove independently of / (FatFs).
    {
        auto f = ns->create("/tmp/mount_check.txt", fs::OpenMode::ReadWrite, fs::Mode::DefaultFile);
        KTEST_ASSERT(f.has_value());
        const char msg[] = "tmp-memfs-ok";
        const auto w = (*f)->write(std::as_bytes(std::span{msg, sizeof(msg) - 1}));
        KTEST_ASSERT(w.has_value());
        KTEST_EXPECT_EQ(*w, sizeof(msg) - 1);
        KTEST_ASSERT((*f)->seek(0, fs::SeekWhence::Set).has_value());
        char buf[32]{};
        const auto r = (*f)->read(std::as_writable_bytes(std::span{buf, sizeof(buf)}));
        KTEST_ASSERT(r.has_value());
        KTEST_EXPECT_EQ(*r, sizeof(msg) - 1);
        KTEST_EXPECT_EQ(memcmp(buf, msg, sizeof(msg) - 1), 0);
        f->reset();
        KTEST_EXPECT(ns->remove("/tmp/mount_check.txt").has_value());
    }

    // 3. Copy /bin/toolbox into /tmp/tb_copy and create /tmp/bad_elf for U-mode spawn checks.
    {
        auto src = ns->open("/bin/toolbox", fs::OpenMode::Read);
        KTEST_ASSERT(src.has_value());
        auto dst = ns->create("/tmp/tb_copy", fs::OpenMode::Write, fs::Mode::DefaultFile);
        KTEST_ASSERT(dst.has_value());
        std::byte chunk[512]{};
        while(true) {
            const auto n = (*src)->read(chunk);
            KTEST_ASSERT(n.has_value());
            if(*n == 0) {
                break;
            }
            const auto w = (*dst)->write(std::span<const std::byte>{chunk, *n});
            KTEST_ASSERT(w.has_value());
            KTEST_EXPECT_EQ(*w, *n);
        }
    }
    {
        auto bad = ns->create("/tmp/bad_elf", fs::OpenMode::Write, fs::Mode::DefaultFile);
        KTEST_ASSERT(bad.has_value());
        const char junk[] = "not an elf executable";
        const auto w = (*bad)->write(std::as_bytes(std::span{junk, sizeof(junk) - 1}));
        KTEST_ASSERT(w.has_value());
    }

    // 4. U-mode spawn: relative path from /bin, /tmp/tb_copy, and ISDIR/NOEXEC error paths.
    run_umode_prog("vfs_rootfs_spawn", true, [](ProgBuilder& p, DataPool& d) {
        const int32_t s_bin = d.add_str("/bin");
        const int32_t s_toolbox = d.add_str("toolbox");
        const int32_t s_copy = d.add_str("/tmp/tb_copy");
        const int32_t s_null = d.add_str("/dev/null");
        const int32_t s_bad = d.add_str("/tmp/bad_elf");
        const int32_t buf_wait = d.alloc_bytes(sizeof(uapi::wait_status), 8);

        // spawn("/bin") -> ISDIR
        p.data_ptr(A0, s_bin);
        p.li32(A1, 4);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::ISDIR), 1);

        // spawn("/dev/null") -> NOEXEC
        p.data_ptr(A0, s_null);
        p.li32(A1, 9);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOEXEC), 2);

        // spawn("/tmp/bad_elf") -> NOEXEC
        p.data_ptr(A0, s_bad);
        p.li32(A1, 12);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_ne(A0, static_cast<int32_t>(uapi::err::NOEXEC), 3);

        // chdir("/bin") then spawn("toolbox") (relative path on FatFs). The default argv
        // yields argc=1, argv[0]="toolbox", so toolbox prints help and exits 0.
        p.data_ptr(A0, s_bin);
        p.li32(A1, 4);
        p.syscall(uapi::sys::CHDIR);
        p.fail_if_ne(A0, 0, 4);

        p.data_ptr(A0, s_toolbox);
        p.li32(A1, 7);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 5);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_wait);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 6);
        p.data_ptr(T0, buf_wait);
        p.emit(rv_ld(T1, T0, 0));
        p.fail_if_ne(T1, 0, 7);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 8);

        // spawn("/tmp/tb_copy") (from MemFs).
        p.data_ptr(A0, s_copy);
        p.li32(A1, 12);
        p.li32(A2, 0);
        p.syscall(uapi::sys::SPAWN);
        p.fail_if_lt(A0, 0, 9);
        p.mv(S2, A0);

        p.mv(A0, S2);
        p.data_ptr(A1, buf_wait);
        p.syscall(uapi::sys::WAIT);
        p.fail_if_ne(A0, 0, 10);
        p.data_ptr(T0, buf_wait);
        p.emit(rv_ld(T1, T0, 0));
        p.fail_if_ne(T1, 0, 11);
        p.mv(A0, S2);
        p.syscall(uapi::sys::CLOSE);
        p.fail_if_ne(A0, 0, 12);

        p.li32(A0, 0);
        p.syscall(uapi::sys::EXIT_GROUP);
    });

    KTEST_EXPECT(ns->remove("/tmp/tb_copy").has_value());
    KTEST_EXPECT(ns->remove("/tmp/bad_elf").has_value());
}
