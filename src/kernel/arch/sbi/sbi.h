#pragma once

// Typed C++ wrappers over the reflected `extern "C"` SBI ABI declared in
// `arch/sbi/decl.h`.
//
// Extension sub-namespaces mirror the SBI v3.0 specification:
//   - `sbi::base`: spec guarantees success; returns semantic values directly.
//   - All other extensions return `sbi::Result<T>` (`std::expected<T, Error>`).
//
// `sbi::raw_call()` remains available for dynamic forwarding of unknown or
// vendor-specific SBI calls (e.g. future hypervisor proxying).

#include <cstdint>
#include <expected>

#include "arch/sbi/decl.h"
#include "arch/sbi/types.h"
#include "mm/addr.h"

namespace sbi {

// Dynamic low-level SBI ecall escape hatch for runtime-determined (EID, FID).
[[nodiscard]] Ret raw_call(uint64_t eid,
                           uint64_t fid,
                           uint64_t a0 = 0,
                           uint64_t a1 = 0,
                           uint64_t a2 = 0,
                           uint64_t a3 = 0,
                           uint64_t a4 = 0,
                           uint64_t a5 = 0) noexcept;

namespace detail {

[[nodiscard]] constexpr Result<void> to_void_result(Ret ret) noexcept {
    if(ret.error != Error::Success) {
        return std::unexpected(ret.error);
    }
    return {};
}

[[nodiscard]] constexpr Result<uint64_t> to_u64_result(Ret ret) noexcept {
    if(ret.error != Error::Success) {
        return std::unexpected(ret.error);
    }
    return static_cast<uint64_t>(ret.value);
}

}  // namespace detail

namespace base {

[[nodiscard]] inline SpecVersion spec_version() noexcept {
    const Ret ret = abi::sbi_get_spec_version();
    if(ret.error != Error::Success) {
        return SpecVersion{0, 0};
    }
    const uint64_t raw = static_cast<uint64_t>(ret.value);
    return SpecVersion{
        .major = static_cast<uint32_t>((raw >> 24) & 0x7full),
        .minor = static_cast<uint32_t>(raw & 0xffffffull),
    };
}

[[nodiscard]] inline uint64_t impl_id() noexcept {
    return static_cast<uint64_t>(abi::sbi_get_impl_id().value);
}

[[nodiscard]] inline uint64_t impl_version() noexcept {
    return static_cast<uint64_t>(abi::sbi_get_impl_version().value);
}

[[nodiscard]] inline bool probe_extension(uint64_t eid) noexcept {
    const Ret ret = abi::sbi_probe_extension(eid);
    return ret.error == Error::Success && ret.value != 0;
}

[[nodiscard]] inline uint64_t mvendorid() noexcept {
    return static_cast<uint64_t>(abi::sbi_get_mvendorid().value);
}

[[nodiscard]] inline uint64_t marchid() noexcept {
    return static_cast<uint64_t>(abi::sbi_get_marchid().value);
}

[[nodiscard]] inline uint64_t mimpid() noexcept {
    return static_cast<uint64_t>(abi::sbi_get_mimpid().value);
}

}  // namespace base

namespace time {

[[nodiscard]] inline Result<void> set_timer(uint64_t stime_value) noexcept {
    return detail::to_void_result(abi::sbi_set_timer(stime_value));
}

}  // namespace time

namespace ipi {

[[nodiscard]] inline Result<void> send(uint64_t hart_mask, uint64_t hart_mask_base) noexcept {
    return detail::to_void_result(abi::sbi_send_ipi(hart_mask, hart_mask_base));
}

}  // namespace ipi

namespace rfnc {

[[nodiscard]] inline Result<void> remote_fence_i(uint64_t hart_mask,
                                                 uint64_t hart_mask_base) noexcept {
    return detail::to_void_result(abi::sbi_remote_fence_i(hart_mask, hart_mask_base));
}

[[nodiscard]] inline Result<void> remote_sfence_vma(uint64_t hart_mask,
                                                    uint64_t hart_mask_base,
                                                    uint64_t start_addr,
                                                    uint64_t size) noexcept {
    return detail::to_void_result(
        abi::sbi_remote_sfence_vma(hart_mask, hart_mask_base, start_addr, size));
}

[[nodiscard]] inline Result<void> remote_sfence_vma_asid(uint64_t hart_mask,
                                                         uint64_t hart_mask_base,
                                                         uint64_t start_addr,
                                                         uint64_t size,
                                                         uint64_t asid) noexcept {
    return detail::to_void_result(
        abi::sbi_remote_sfence_vma_asid(hart_mask, hart_mask_base, start_addr, size, asid));
}

}  // namespace rfnc

namespace hsm {

[[nodiscard]] inline Result<void> hart_start(uint64_t hartid,
                                             Paddr start_addr,
                                             uint64_t opaque) noexcept {
    return detail::to_void_result(abi::sbi_hart_start(hartid, start_addr, opaque));
}

[[nodiscard]] inline Result<void> hart_stop() noexcept {
    return detail::to_void_result(abi::sbi_hart_stop());
}

[[nodiscard]] inline Result<HartStatus> hart_get_status(uint64_t hartid) noexcept {
    const Ret ret = abi::sbi_hart_get_status(hartid);
    if(ret.error != Error::Success) {
        return std::unexpected(ret.error);
    }
    return static_cast<HartStatus>(static_cast<uint64_t>(ret.value));
}

[[nodiscard]] inline Result<void> hart_suspend(uint32_t suspend_type,
                                               Paddr resume_addr,
                                               uint64_t opaque) noexcept {
    return detail::to_void_result(abi::sbi_hart_suspend(suspend_type, resume_addr, opaque));
}

}  // namespace hsm

namespace srst {

[[nodiscard]] inline Result<void> system_reset(ResetType type, ResetReason reason) noexcept {
    return detail::to_void_result(abi::sbi_system_reset(type, reason));
}

}  // namespace srst

namespace dbcn {

[[nodiscard]] inline Result<uint64_t> write(Paddr base, uint64_t num_bytes) noexcept {
    return detail::to_u64_result(abi::sbi_debug_console_write(num_bytes, to_uint64(base), 0));
}

[[nodiscard]] inline Result<uint64_t> read(Paddr base, uint64_t num_bytes) noexcept {
    return detail::to_u64_result(abi::sbi_debug_console_read(num_bytes, to_uint64(base), 0));
}

[[nodiscard]] inline Result<void> write_byte(uint8_t ch) noexcept {
    return detail::to_void_result(abi::sbi_debug_console_write_byte(ch));
}

}  // namespace dbcn

namespace fwft {

[[nodiscard]] inline Result<void> set(FwftFeature feature,
                                      uint64_t value,
                                      FwftFlags flags = FwftFlags::None) noexcept {
    return detail::to_void_result(abi::sbi_fwft_set(feature, value, flags));
}

[[nodiscard]] inline Result<uint64_t> get(FwftFeature feature) noexcept {
    return detail::to_u64_result(abi::sbi_fwft_get(feature));
}

}  // namespace fwft

}  // namespace sbi
