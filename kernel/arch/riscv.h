#pragma once

#include <cstddef>
#include <cstdint>

#include "util/static_str.h"

namespace riscv {

constexpr uint64_t PGSIZE = 4096;               // bytes per page
constexpr uint64_t PGOFFSET_MASK = PGSIZE - 1;  // low bits that index inside a page
constexpr uint64_t PGSHIFT = 12;                // bits of offset within a page
constexpr uint64_t PGFSHIFT = 10;
using PageTableEntry = uint64_t;

using PageTable = PageTableEntry[PGSIZE / sizeof(PageTableEntry)];

// PTE flag bits. A leaf entry (one with any of R/W/X set) needs at least one of
// R/W/X, W implies R, and hardware or software sets A/D. The kernel enables
// hardware A/D updates (menvcfg.ADUE via SBI FWFT) on every hart before Sv39
// paging is turned on.
//
//   V[0]  valid: the entry is present
//   R[1]  readable
//   W[2]  writable (implies R)
//   X[3]  executable
//   U[4]  accessible from U-mode
//   G[5]  global mapping (unused by this kernel; must remain zero)
//   A[6]  accessed by a translation (read, write or execute)
//   D[7]  dirtied by a store
constexpr uint64_t PTE_V = 0b1ull << 0;
constexpr uint64_t PTE_R = 0b1ull << 1;
constexpr uint64_t PTE_W = 0b1ull << 2;
constexpr uint64_t PTE_X = 0b1ull << 3;
constexpr uint64_t PTE_U = 0b1ull << 4;
constexpr uint64_t PTE_A = 0b1ull << 6;
constexpr uint64_t PTE_D = 0b1ull << 7;

// PTE_PPN_MASK: the physical page number field, bits 53:10, recovered by
// shifting a PTE down by PGFSHIFT. Sv39 uses PPN[43:0], so bits 54-63 are
// reserved: a PTE that sets one of them must not turn those bits into part of a
// physical address.
constexpr uint64_t PTE_PPN_MASK = (0b1ull << 44) - 1;

// PTE_LEAF_MASK: every permission/status bit above, i.e. what a leaf may carry
// in addition to V. Bits outside the mask (including G[5]) must be zero in a
// leaf PTE emitted by this kernel.
constexpr uint64_t PTE_LEAF_MASK = PTE_R | PTE_W | PTE_X | PTE_U | PTE_A | PTE_D;

// Sv39 paging geometry and leaf permission masks. Base 4 KiB page constants
// (PGSIZE/PGSHIFT/PGOFFSET_MASK) and PTE_* bit definitions live in `riscv::`
// above for shared use across subsystems.
namespace sv39 {

constexpr uint64_t PGSIZE_2M = 1ull << 21;
constexpr uint64_t PGSIZE_1G = 1ull << 30;
constexpr size_t LEVELS = 3;
constexpr uint64_t VPN_BITS = 9;
constexpr uint64_t VPN_MASK = (1ull << VPN_BITS) - 1;
constexpr uint64_t VA_BITS = 39;
constexpr uint64_t CANONICAL_SHIFT = 64 - VA_BITS;
constexpr uint64_t HALF_SIZE = 1ull << (VA_BITS - 1);
constexpr size_t ENTRIES_PER_TABLE = PGSIZE / sizeof(PageTableEntry);
constexpr uint64_t PTE_RWX = PTE_R | PTE_W | PTE_X;

}  // namespace sv39

// A CSR or GPR named at the type level. Keeping them as distinct tag types
// prevents passing a GPR to a CSR instruction or a CSR to read()/write() at
// compile time instead of failing in the assembler.
template <auto Reg>
struct csr_register {
    static constexpr auto value = Reg;
};

template <auto Reg>
struct gpr_register {
    static constexpr auto value = Reg;
};

namespace registers {

#define CSR(name) constexpr csr_register<StaticString{#name}> name
#define GPR(name) constexpr gpr_register<StaticString{#name}> name

// S-mode CSRs.
CSR(sstatus);
CSR(satp);
CSR(sie);
CSR(sip);

// S-mode trap CSRs.
//
// stvec: trap vector and mode; fields in csr::stvec.
CSR(stvec);
// sepc: the pc saved on trap entry. Bit 0 always reads as zero.
CSR(sepc);
// scause: the trap cause; fields in csr::scause.
CSR(scause);
// stval: cause-specific trap value: the faulting address for the memory
// exceptions, the offending instruction bits for an illegal instruction, and
// so on.
CSR(stval);

CSR(sscratch);

CSR(stimecmp);

CSR(time);

// tp is a GPR (thread pointer), not a CSR: only read()/write() accept it.
GPR(tp);

#undef GPR
#undef CSR

}  // namespace registers

// Field encodings of the CSRs the kernel programs, grouped by CSR. They stay
// plain uint64_t masks/values so they can be combined with the csr* helpers
// below and ordinary integer arithmetic.
namespace csr {

namespace sstatus {
// SIE[1]: global interrupt enable for S-mode. While it is clear no S-mode
// interrupt is taken; the sources stay pending rather than being dropped.
constexpr uint64_t SIE = 0b1ull << 1;

// SPIE[5]: indicates whether supervisor interrupts were enabled prior to trapping into supervisor
// mode When a trap is taken into supervisor mode, SPIE is set to SIE, and SIE is set to 0. When an
// SRET instruction is executed, SIE is set to SPIE, then SPIE is set to 1.
constexpr uint64_t SPIE = 0b1ull << 5;

// SPP[8]: the privilege mode sret returns to: 0 = U, 1 = S. Trap entry saves
// the interrupted mode here, and sret switches to it and then clears SPP to U.
// A handler that means to resume in S-mode must therefore preserve and restore
// the bit itself.
constexpr uint64_t SPP = 0b1ull << 8;

// FS[14:13]: 00 = Off, 01 = Initial, 10 = Clean, 11 = Dirty. Any F/D
// instruction traps while FS is Off, even if the hart implements F/D.
constexpr uint64_t FS_MASK = 0b11ull << 13;
constexpr uint64_t FS_INITIAL = 0b01ull << 13;
}  // namespace sstatus

namespace stvec {
// BASE[63:2]: address of the trap handler. Bits 1:0 carry the mode, so the
// handler must be 4-byte aligned.
constexpr uint64_t BASE_MASK = ~0b11ull;

// MODE[1:0]: 0 = Direct, 1 = Vectored, 2/3 reserved. Direct sends every trap to
// BASE; Vectored sends exceptions to BASE and interrupts to BASE + 4 * cause.
constexpr uint64_t MODE_MASK = 0b11ull;
constexpr uint64_t MODE_DIRECT = 0b00ull;
constexpr uint64_t MODE_VECTORED = 0b01ull;
}  // namespace stvec

namespace sie {
// Per-source interrupt enables for interrupts delegated to S-mode; sstatus.SIE
// must also be set for any of them to be delivered.
//
// SSIE[1]: S-mode software interrupt enable.
constexpr uint64_t SSIE = 0b1ull << 1;

// STIE[5]: S-mode timer interrupt enable.
constexpr uint64_t STIE = 0b1ull << 5;

// SEIE[9]: S-mode external interrupt enable.
constexpr uint64_t SEIE = 0b1ull << 9;

}  // namespace sie

namespace sip {
// SSIP[1]: S-mode software interrupt pending (cleared by S-mode after an IPI).
constexpr uint64_t SSIP = 0b1ull << 1;
}  // namespace sip

namespace scause {
// INTERRUPT[63]: 0 = the code is an exception, 1 = it is an interrupt.
constexpr uint64_t INTERRUPT = 0b1ull << 63;

// CODE[62:0]: the exception code or interrupt cause. The S-mode interrupt
// causes are the bit *indices* of the matching sie enables: SSI = 1, STI = 5,
// SEI = 9. An enable is 1 << index, so a mask must not be ORed into a cause.
constexpr uint64_t CODE_MASK = (0b1ull << 63) - 1;

// Supervisor interrupt causes.
constexpr uint64_t SSI = 1;
constexpr uint64_t STI = 5;
constexpr uint64_t SEI = 9;

// Supervisor software interrupt
constexpr uint64_t SOFT_INT = INTERRUPT | SSI;
// Supervisor timer interrupt
constexpr uint64_t TIME_INT = INTERRUPT | STI;
// Supervisor external interrupt
constexpr uint64_t EXT_INT = INTERRUPT | SEI;

// Environment call from U-mode
constexpr uint64_t U_ECALL = 8;
// Load page fault
constexpr uint64_t LOAD_PAGE_FAULT = 13;
// Store/AMO page fault
constexpr uint64_t STORE_PAGE_FAULT = 15;

}  // namespace scause

namespace satp {
// MODE[63:60]: 0 = Bare (no translation, addresses are physical), 8 = Sv39.
constexpr uint64_t MODE_MASK = 0xfull << 60;
constexpr uint64_t MODE_SV39 = 8ull << 60;

// PPN[43:0]: physical page number of the root page table. The page offset
// inside it is PGSHIFT bits, so the root address is PPN << PGSHIFT.
constexpr uint64_t PPN_MASK = (0b1ull << 44) - 1;
}  // namespace satp

}  // namespace csr

#ifdef __riscv

// CSR access instructions (Zicsr).
//
// Each instruction reads the old CSR value, then writes a new one, sets bits,
// or clears bits. The register forms take their operand from a GPR:
//
//   csrrw  write `value`
//   csrrs  set the bits in `mask`
//   csrrc  clear the bits in `mask`
//
// and the immediate forms csrrwi/csrrsi/csrrci do the same with a 5-bit
// unsigned zimm instead of a GPR, so their immediate must be a compile-time
// constant. The pseudo-instructions csrr, csrw, csrs and csrc are the "the old
// value is uninteresting" spellings of csrrs/csrrw/csrrs/csrrc with rd = x0.
// The non-void helpers return the old value, i.e. the rd register of the
// instruction.
//
// Setting or clearing with a zero rs1/zimm does not write the CSR at all, so
// csrs(reg, 0) cannot trigger a write side effect; csrrw always writes.
//
// Note the operand order: csrr reads a CSR into a GPR, so the assembled text is
// "csrr <rd>, <csr>", e.g. "csrr %0, sstatus"; the write helpers put the CSR
// first, as the pseudo-instructions spell it ("csrs sstatus, %0"). Operands are
// constrained with "rK": the K alternative lets GCC substitute a 0..31 constant
// directly, and GNU as then selects the matching immediate encoding, so
// csrs(sstatus, 2) assembles to csrrsi rather than a separate li.
// format_staticstr() checks the template at compile time, and the parenthesised
// expression selects GCC's constexpr-string protocol for the asm operand (an
// object with `size` and `data` members).
template <auto R>
constexpr uint64_t csrr(csr_register<R>) noexcept {
    uint64_t value;
    asm volatile((format_staticstr("csrr %0, {}", R)) : "=r"(value));
    return value;
}

template <auto R>
constexpr void csrw(csr_register<R>, uint64_t value) noexcept {
    asm volatile((format_staticstr("csrw {}, %0", R)) : : "rK"(value) : "memory");
}

template <auto R>
constexpr void csrs(csr_register<R>, uint64_t mask) noexcept {
    asm volatile((format_staticstr("csrs {}, %0", R)) : : "rK"(mask) : "memory");
}

template <auto R>
constexpr void csrc(csr_register<R>, uint64_t mask) noexcept {
    asm volatile((format_staticstr("csrc {}, %0", R)) : : "rK"(mask) : "memory");
}

// The read-modify-write forms also return the value the CSR held before the
// instruction ran. Prefer them over a csrr+csrw round trip for fields the
// hardware also updates (sstatus.FS turns Dirty on the first FP instruction,
// for example), because the read-modify-write happens inside a single CSR
// instruction.
template <auto R>
constexpr uint64_t csrrw(csr_register<R>, uint64_t value) noexcept {
    uint64_t previous;
    asm volatile((format_staticstr("csrrw %0, {}, %1", R))
                 : "=r"(previous)
                 : "rK"(value)
                 : "memory");
    return previous;
}

template <auto R>
constexpr uint64_t csrrs(csr_register<R>, uint64_t mask) noexcept {
    uint64_t previous;
    asm volatile((format_staticstr("csrrs %0, {}, %1", R))
                 : "=r"(previous)
                 : "rK"(mask)
                 : "memory");
    return previous;
}

template <auto R>
constexpr uint64_t csrrc(csr_register<R>, uint64_t mask) noexcept {
    uint64_t previous;
    asm volatile((format_staticstr("csrrc %0, {}, %1", R))
                 : "=r"(previous)
                 : "rK"(mask)
                 : "memory");
    return previous;
}

// Plain GPR access (not CSR instructions), constrained to gpr_register so a CSR
// cannot be passed here by mistake.
template <auto R>
constexpr uint64_t read(gpr_register<R>) noexcept {
    uint64_t value;
    asm volatile((format_staticstr("mv %0, {}", R)) : "=r"(value));
    return value;
}

template <auto R>
constexpr void write(gpr_register<R>, uint64_t value) noexcept {
    asm volatile((format_staticstr("mv {}, %0", R)) : : "r"(value) : "memory");
}

// Global S-mode interrupt enable (sstatus.SIE): the one bit that decides
// whether a pending source delegated to S-mode becomes a trap. intr_on() and
// intr_off() are the plain toggles; is_intr_on() reports the current state and
// changes nothing.
inline void intr_on() noexcept {
    csrs(registers::sstatus, csr::sstatus::SIE);
}

inline void intr_off() noexcept {
    csrc(registers::sstatus, csr::sstatus::SIE);
}

// Disable S-mode interrupts and report whether they were enabled before, in a
// single CSR instruction. The read-and-clear must not be split: a trap between
// a separate is_intr_on() and intr_off() can run the scheduler and change the
// state the caller meant to preserve. Pair it with intr_restore().
[[nodiscard]] inline bool intr_save() noexcept {
    return (csrrc(registers::sstatus, csr::sstatus::SIE) & csr::sstatus::SIE) != 0;
}

// Put sstatus.SIE back to the value intr_save() reported.
inline void intr_restore(bool enabled) noexcept {
    if(enabled) {
        intr_on();
    } else {
        intr_off();
    }
}

[[nodiscard]] inline bool is_intr_on() noexcept {
    return (csrr(registers::sstatus) & csr::sstatus::SIE) != 0;
}

// Wait for an interrupt. wfi may return spuriously (and with every interrupt
// disabled it can return immediately), so callers must loop around it.
inline void wfi() noexcept {
    asm volatile("wfi" : : : "memory");
}

// Make earlier stores to instruction memory visible to instruction fetch, e.g.
// after copying code.
inline void fence_i() noexcept {
    asm volatile("fence.i" : : : "memory");
}

// Flush address-translation caches after changing satp or a page table entry.
inline void sfence_vma() noexcept {
    asm volatile("sfence.vma" : : : "memory");
}

// Flush address-translation cache entries covering virtual address `va` across
// all ASIDs.
inline void sfence_vma(uint64_t va) noexcept {
    asm volatile("sfence.vma %0, zero" : : "r"(va) : "memory");
}

#endif  // __riscv

// sret is deliberately not wrapped as a function. It does not return in the C
// sense: the instruction after it runs in the target privilege mode with
// whatever GPRs the trap frame restored. An out-of-line wrapper would clobber
// the registers it should restore, and an inline one would hide the fact that
// the caller must not emit a normal epilogue. sret stays in tvec.S.

}  // namespace riscv
