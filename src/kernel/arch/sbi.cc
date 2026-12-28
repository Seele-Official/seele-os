#include "arch/sbi.h"

namespace sbi {

Ret call(uint64_t eid,
         uint64_t fid,
         uint64_t a0,
         uint64_t a1,
         uint64_t a2,
         uint64_t a3,
         uint64_t a4,
         uint64_t a5) noexcept {
    register uint64_t r0 asm("a0") = a0;
    register uint64_t r1 asm("a1") = a1;
    register uint64_t r2 asm("a2") = a2;
    register uint64_t r3 asm("a3") = a3;
    register uint64_t r4 asm("a4") = a4;
    register uint64_t r5 asm("a5") = a5;
    register uint64_t r6 asm("a6") = fid;
    register uint64_t r7 asm("a7") = eid;
    asm volatile("ecall"
                 : "+r"(r0), "+r"(r1)
                 : "r"(r2), "r"(r3), "r"(r4), "r"(r5), "r"(r6), "r"(r7)
                 : "memory");
    return Ret{static_cast<int64_t>(r0), static_cast<int64_t>(r1)};
}

SpecVersion spec_version() noexcept {
    const Ret ret = call(EID_BASE, 0);
    if(ret.error != SUCCESS) {
        return SpecVersion{0, 0};
    }
    const uint64_t raw = static_cast<uint64_t>(ret.value);
    return SpecVersion{
        .major = static_cast<uint32_t>((raw >> 24) & 0x7full),
        .minor = static_cast<uint32_t>(raw & 0xffffffull),
    };
}

int64_t impl_id() noexcept {
    return call(EID_BASE, 1).value;
}

int64_t impl_version() noexcept {
    return call(EID_BASE, 2).value;
}

bool probe_extension(uint64_t eid) noexcept {
    const Ret ret = call(EID_BASE, 3, eid);
    return ret.error == SUCCESS && ret.value != 0;
}

Ret set_timer(uint64_t stime_value) noexcept {
    return call(EID_TIME, 0, stime_value);
}

Ret hart_start(uint64_t hartid, Paddr start_addr, uint64_t opaque) noexcept {
    return call(EID_HSM, 0, hartid, to_uint64(start_addr), opaque);
}

Ret hart_stop() noexcept {
    return call(EID_HSM, 1);
}

Ret hart_get_status(uint64_t hartid) noexcept {
    return call(EID_HSM, 2, hartid);
}

Ret system_reset(ResetType type, ResetReason reason) noexcept {
    return call(EID_SRST, 0, static_cast<uint32_t>(type), static_cast<uint32_t>(reason));
}

Ret debug_console_write_byte(uint8_t ch) noexcept {
    return call(EID_DBCN, 2, ch);
}

}  // namespace sbi
