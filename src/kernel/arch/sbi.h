#pragma once

// RISC-V Supervisor Binary Interface (SBI) wrapper for pure S-mode operation.
//
// All calls follow the standard SBI ecall convention: extension ID in a7,
// function ID in a6, arguments in a0..a5, error in a0, and return value in a1.

#include <cstdint>

#include "mm/addr.h"

namespace sbi {

struct Ret {
    int64_t error;
    int64_t value;
};

// Standard SBI error codes.
constexpr int64_t SUCCESS = 0;
constexpr int64_t ERR_FAILED = -1;
constexpr int64_t ERR_NOT_SUPPORTED = -2;
constexpr int64_t ERR_INVALID_PARAM = -3;
constexpr int64_t ERR_DENIED = -4;
constexpr int64_t ERR_INVALID_ADDRESS = -5;
constexpr int64_t ERR_ALREADY_AVAILABLE = -6;
constexpr int64_t ERR_ALREADY_STARTED = -7;
constexpr int64_t ERR_ALREADY_STOPPED = -8;
constexpr int64_t ERR_NO_SHMEM = -9;

// SBI extension IDs used by this kernel.
constexpr uint64_t EID_BASE = 0x10;
constexpr uint64_t EID_TIME = 0x54494D45;
constexpr uint64_t EID_HSM = 0x48534D;
constexpr uint64_t EID_SRST = 0x53525354;
constexpr uint64_t EID_DBCN = 0x4442434E;

struct SpecVersion {
    uint32_t major;
    uint32_t minor;
};

enum class ResetType : uint32_t {
    Shutdown = 0,
    ColdReboot = 1,
    WarmReboot = 2,
};

enum class ResetReason : uint32_t {
    NoReason = 0,
    SystemFailure = 1,
};

Ret call(uint64_t eid,
         uint64_t fid,
         uint64_t a0 = 0,
         uint64_t a1 = 0,
         uint64_t a2 = 0,
         uint64_t a3 = 0,
         uint64_t a4 = 0,
         uint64_t a5 = 0) noexcept;

// Base extension (EID_BASE).
SpecVersion spec_version() noexcept;
int64_t impl_id() noexcept;
int64_t impl_version() noexcept;
bool probe_extension(uint64_t eid) noexcept;

// Timer extension (EID_TIME).
Ret set_timer(uint64_t stime_value) noexcept;

// Hart State Management extension (EID_HSM).
Ret hart_start(uint64_t hartid, Paddr start_addr, uint64_t opaque) noexcept;
Ret hart_stop() noexcept;
Ret hart_get_status(uint64_t hartid) noexcept;

// System Reset extension (EID_SRST).
Ret system_reset(ResetType type, ResetReason reason) noexcept;

// Debug Console extension (EID_DBCN).
Ret debug_console_write_byte(uint8_t ch) noexcept;

}  // namespace sbi
