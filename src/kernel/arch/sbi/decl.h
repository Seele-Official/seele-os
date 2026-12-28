#pragma once

// Raw `extern "C"` SBI call declarations grouped in `sbi::abi` and annotated
// with `sbi::call_id`.
//
// All calls follow the standard SBI ecall register convention:
//   a7      extension ID (EID)
//   a6      function ID (FID)
//   a0..a5  arguments
//   a0, a1  return value (`sbi::Ret`: error in a0, value in a1)
//
// `arch/sbi/table.h` reflects over `sbi::abi` to validate signatures and build
// `sbi::SBI_TABLE`:
//   - `arch/sbi/stubs.cc` emits one `.text.<name>` ecall stub per entry.
//   - `arch/sbi/sbi.h` exposes typed C++ extension-namespace wrappers.

#include <cstdint>

#include "arch/sbi/types.h"
#include "mm/addr.h"

namespace sbi {

// C++26 reflection annotation binding an SBI declaration in `sbi::abi` to its
// standard (EID, FID) pair.
struct call_id {
    uint64_t eid;
    uint64_t fid;
};

}  // namespace sbi

namespace sbi::abi {

extern "C" {

    // Base extension (EID = 0x10).
    [[= sbi::call_id{sbi::eid::BASE, 0}]] [[nodiscard]] sbi::Ret sbi_get_spec_version() noexcept;

    [[= sbi::call_id{sbi::eid::BASE, 1}]] [[nodiscard]] sbi::Ret sbi_get_impl_id() noexcept;

    [[= sbi::call_id{sbi::eid::BASE, 2}]] [[nodiscard]] sbi::Ret sbi_get_impl_version() noexcept;

    [[= sbi::call_id{sbi::eid::BASE,
                     3}]] [[nodiscard]] sbi::Ret sbi_probe_extension(uint64_t eid) noexcept;

    [[= sbi::call_id{sbi::eid::BASE, 4}]] [[nodiscard]] sbi::Ret sbi_get_mvendorid() noexcept;

    [[= sbi::call_id{sbi::eid::BASE, 5}]] [[nodiscard]] sbi::Ret sbi_get_marchid() noexcept;

    [[= sbi::call_id{sbi::eid::BASE, 6}]] [[nodiscard]] sbi::Ret sbi_get_mimpid() noexcept;

    // Timer extension (EID = 0x54494D45).
    [[= sbi::call_id{sbi::eid::TIME,
                     0}]] [[nodiscard]] sbi::Ret sbi_set_timer(uint64_t stime_value) noexcept;

    // IPI extension (EID = 0x735049).
    [[= sbi::call_id{sbi::eid::IPI, 0}]] [[nodiscard]] sbi::Ret
        sbi_send_ipi(uint64_t hart_mask, uint64_t hart_mask_base) noexcept;

    // RFENCE extension (EID = 0x52464E43).
    [[= sbi::call_id{sbi::eid::RFNC, 0}]] [[nodiscard]] sbi::Ret
        sbi_remote_fence_i(uint64_t hart_mask, uint64_t hart_mask_base) noexcept;

    [[= sbi::call_id{sbi::eid::RFNC,
                     1}]] [[nodiscard]] sbi::Ret sbi_remote_sfence_vma(uint64_t hart_mask,
                                                                       uint64_t hart_mask_base,
                                                                       uint64_t start_addr,
                                                                       uint64_t size) noexcept;

    [[= sbi::call_id{sbi::eid::RFNC,
                     2}]] [[nodiscard]] sbi::Ret sbi_remote_sfence_vma_asid(uint64_t hart_mask,
                                                                            uint64_t hart_mask_base,
                                                                            uint64_t start_addr,
                                                                            uint64_t size,
                                                                            uint64_t asid) noexcept;

    // Hart State Management extension (EID = 0x48534D).
    [[= sbi::call_id{sbi::eid::HSM, 0}]] [[nodiscard]] sbi::Ret
        sbi_hart_start(uint64_t hartid, Paddr start_addr, uint64_t opaque) noexcept;

    [[= sbi::call_id{sbi::eid::HSM, 1}]] [[nodiscard]] sbi::Ret sbi_hart_stop() noexcept;

    [[= sbi::call_id{sbi::eid::HSM,
                     2}]] [[nodiscard]] sbi::Ret sbi_hart_get_status(uint64_t hartid) noexcept;

    [[= sbi::call_id{sbi::eid::HSM, 3}]] [[nodiscard]] sbi::Ret
        sbi_hart_suspend(uint32_t suspend_type, Paddr resume_addr, uint64_t opaque) noexcept;

    // System Reset extension (EID = 0x53525354).
    [[= sbi::call_id{sbi::eid::SRST, 0}]] [[nodiscard]] sbi::Ret
        sbi_system_reset(sbi::ResetType reset_type, sbi::ResetReason reset_reason) noexcept;

    // Debug Console extension (EID = 0x4442434E).
    [[= sbi::call_id{sbi::eid::DBCN, 0}]] [[nodiscard]] sbi::Ret
        sbi_debug_console_write(uint64_t num_bytes,
                                uint64_t base_addr_lo,
                                uint64_t base_addr_hi) noexcept;

    [[= sbi::call_id{sbi::eid::DBCN, 1}]] [[nodiscard]] sbi::Ret
        sbi_debug_console_read(uint64_t num_bytes,
                               uint64_t base_addr_lo,
                               uint64_t base_addr_hi) noexcept;

    [[= sbi::call_id{sbi::eid::DBCN, 2}]] [[nodiscard]] sbi::Ret
        sbi_debug_console_write_byte(uint8_t byte) noexcept;

    // Firmware Features extension (EID = 0x46574654).
    [[= sbi::call_id{sbi::eid::FWFT, 0}]] [[nodiscard]] sbi::Ret
        sbi_fwft_set(sbi::FwftFeature feature, uint64_t value, sbi::FwftFlags flags) noexcept;

    [[= sbi::call_id{sbi::eid::FWFT,
                     1}]] [[nodiscard]] sbi::Ret sbi_fwft_get(sbi::FwftFeature feature) noexcept;

}  // extern "C"

}  // namespace sbi::abi
