#pragma once

// Minimal RV64I machine-code encoders and U-mode payload builders shared
// across kernel process, user-syscall, and VFS tests.

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <string.h>

#include "arch/riscv.h"
#include "mm/addr.h"
#include "uapi/syscall.h"
#include "util/assert.h"

namespace ktest::rv {

// Standard RV64I instruction encoders.
[[nodiscard]] constexpr uint32_t rv_addi(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (0u << 12) | (rd << 7) |
           0x13u;
}

[[nodiscard]] constexpr uint32_t rv_andi(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (7u << 12) | (rd << 7) |
           0x13u;
}

[[nodiscard]] constexpr uint32_t rv_add(uint32_t rd, uint32_t rs1, uint32_t rs2) noexcept {
    return (0u << 25) | (rs2 << 20) | (rs1 << 15) | (0u << 12) | (rd << 7) | 0x33u;
}

[[nodiscard]] constexpr uint32_t rv_lui(uint32_t rd, uint32_t imm20) noexcept {
    return (imm20 << 12) | (rd << 7) | 0x37u;
}

[[nodiscard]] constexpr uint32_t rv_auipc(uint32_t rd, uint32_t imm20) noexcept {
    return (imm20 << 12) | (rd << 7) | 0x17u;
}

[[nodiscard]] constexpr uint32_t rv_lw(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (2u << 12) | (rd << 7) |
           0x03u;
}

[[nodiscard]] constexpr uint32_t rv_ld(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (3u << 12) | (rd << 7) |
           0x03u;
}

[[nodiscard]] constexpr uint32_t rv_lbu(uint32_t rd, uint32_t rs1, int32_t imm) noexcept {
    return ((static_cast<uint32_t>(imm) & 0xfffu) << 20) | (rs1 << 15) | (4u << 12) | (rd << 7) |
           0x03u;
}

[[nodiscard]] constexpr uint32_t rv_sd(uint32_t rs2, uint32_t rs1, int32_t imm) noexcept {
    const uint32_t u = static_cast<uint32_t>(imm);
    const uint32_t imm11_5 = (u >> 5) & 0x7fu;
    const uint32_t imm4_0 = u & 0x1fu;
    return (imm11_5 << 25) | (rs2 << 20) | (rs1 << 15) | (3u << 12) | (imm4_0 << 7) | 0x23u;
}

[[nodiscard]] constexpr uint32_t
    rv_branch(uint32_t funct3, uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    const uint32_t u = static_cast<uint32_t>(offset);
    const uint32_t imm12 = (u >> 12) & 0x1u;
    const uint32_t imm10_5 = (u >> 5) & 0x3fu;
    const uint32_t imm4_1 = (u >> 1) & 0xfu;
    const uint32_t imm11 = (u >> 11) & 0x1u;
    return (imm12 << 31) | (imm10_5 << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) |
           (imm4_1 << 8) | (imm11 << 7) | 0x63u;
}

[[nodiscard]] constexpr uint32_t rv_beq(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(0u, rs1, rs2, offset);
}

[[nodiscard]] constexpr uint32_t rv_bne(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(1u, rs1, rs2, offset);
}

[[nodiscard]] constexpr uint32_t rv_blt(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(4u, rs1, rs2, offset);
}

[[nodiscard]] constexpr uint32_t rv_bge(uint32_t rs1, uint32_t rs2, int32_t offset) noexcept {
    return rv_branch(5u, rs1, rs2, offset);
}

[[nodiscard]] constexpr uint32_t rv_jal(uint32_t rd, int32_t offset) noexcept {
    const uint32_t u = static_cast<uint32_t>(offset);
    const uint32_t imm20 = (u >> 20) & 0x1u;
    const uint32_t imm10_1 = (u >> 1) & 0x3ffu;
    const uint32_t imm11 = (u >> 11) & 0x1u;
    const uint32_t imm19_12 = (u >> 12) & 0xffu;
    return (imm20 << 31) | (imm10_1 << 21) | (imm11 << 20) | (imm19_12 << 12) | (rd << 7) | 0x6fu;
}

inline constexpr uint32_t RV_ECALL = 0x00000073u;

// Common RISC-V integer register indices.
inline constexpr uint32_t X0 = 0;
inline constexpr uint32_t T0 = 5;
inline constexpr uint32_t T1 = 6;
inline constexpr uint32_t T2 = 7;
inline constexpr uint32_t S1 = 9;
inline constexpr uint32_t A0 = 10;
inline constexpr uint32_t A1 = 11;
inline constexpr uint32_t A2 = 12;
inline constexpr uint32_t A3 = 13;
inline constexpr uint32_t A7 = 17;
inline constexpr uint32_t S2 = 18;
inline constexpr uint32_t S3 = 19;
inline constexpr uint32_t S4 = 20;
inline constexpr uint32_t S5 = 21;
inline constexpr uint32_t S6 = 22;
inline constexpr uint32_t T3 = 28;
inline constexpr uint32_t T4 = 29;

// Bump allocator carving strings and structs out of a 1-page U-mode data page.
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

// Lightweight RV64I snippet emitter targeting a pre-mapped U-mode code page.
// Methods assuming a data page expect `S1` to hold the data page's user base.
struct ProgBuilder {
    static constexpr size_t MAX_INSNS = riscv::PGSIZE / sizeof(uint32_t);

    uint32_t* buf = nullptr;
    size_t count = 0;

    void emit(uint32_t insn) noexcept {
        SEELE_ASSERT(this->count < MAX_INSNS,
                     "ktest::rv: U-mode snippet exceeded 1-page code buffer");
        this->buf[this->count++] = insn;
    }

    void li_small(uint32_t rd, int32_t imm12) noexcept {
        emit(rv_addi(rd, X0, imm12));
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

    // Exit with `fail_code` if `reg != expected`.
    void fail_if_ne(uint32_t reg, int32_t expected, int32_t fail_code) noexcept {
        li32(T1, expected);
        const size_t br_idx = this->count;
        emit(0);
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
        const size_t done_idx = this->count;
        this->buf[br_idx] = rv_beq(reg, T1, static_cast<int32_t>((done_idx - br_idx) * 4));
    }

    // Exit with `fail_code` if `reg != *(uint64_t*)(S1 + expected_off)`.
    void fail_if_ne64_off(uint32_t reg, int32_t expected_off, int32_t fail_code) noexcept {
        data_ptr(T0, expected_off);
        emit(rv_ld(T1, T0, 0));
        const size_t br_idx = this->count;
        emit(0);
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
        const size_t done_idx = this->count;
        this->buf[br_idx] = rv_beq(reg, T1, static_cast<int32_t>((done_idx - br_idx) * 4));
    }

    // Exit with `fail_code` if `reg < min_val` (signed).
    void fail_if_lt(uint32_t reg, int32_t min_val, int32_t fail_code) noexcept {
        li32(T1, min_val);
        const size_t br_idx = this->count;
        emit(0);
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
        const size_t done_idx = this->count;
        this->buf[br_idx] = rv_bge(reg, T1, static_cast<int32_t>((done_idx - br_idx) * 4));
    }

    // Exit with `fail_code` if `r1 == r2`.
    void fail_if_eq(uint32_t r1, uint32_t r2, int32_t fail_code) noexcept {
        const size_t br_idx = this->count;
        emit(0);
        li32(A0, fail_code);
        syscall(uapi::sys::EXIT_GROUP);
        const size_t done_idx = this->count;
        this->buf[br_idx] = rv_bne(r1, r2, static_cast<int32_t>((done_idx - br_idx) * 4));
    }

    // Exit with `fail_code` if `reg == 0`.
    void fail_if_zero(uint32_t reg, int32_t fail_code) noexcept {
        fail_if_eq(reg, X0, fail_code);
    }

    // Exit with `fail_code` if `len` bytes at `S1 + actual_off` differ from
    // `S1 + expected_off`.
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

}  // namespace ktest::rv
