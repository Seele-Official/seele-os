#pragma once

// Core RISC-V Supervisor Binary Interface (SBI) v3.0 types, error codes,
// extension IDs, and parameter enums.
//
// Host-testable: contains no inline assembly or target-only headers.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <type_traits>

#include "mm/addr.h"
#include "util/enum.h"

namespace sbi {

// Standard SBI v3.0 error codes returned in `a0`.
enum class[[= enum_format{}]] Error : int64_t {
    Success[[= enum_label{"SBI_SUCCESS"}]] = 0,
    Failed[[= enum_label{"SBI_ERR_FAILED"}]] = -1,
    NotSupported[[= enum_label{"SBI_ERR_NOT_SUPPORTED"}]] = -2,
    InvalidParam[[= enum_label{"SBI_ERR_INVALID_PARAM"}]] = -3,
    Denied[[= enum_label{"SBI_ERR_DENIED"}]] = -4,
    InvalidAddress[[= enum_label{"SBI_ERR_INVALID_ADDRESS"}]] = -5,
    AlreadyAvailable[[= enum_label{"SBI_ERR_ALREADY_AVAILABLE"}]] = -6,
    AlreadyStarted[[= enum_label{"SBI_ERR_ALREADY_STARTED"}]] = -7,
    AlreadyStopped[[= enum_label{"SBI_ERR_ALREADY_STOPPED"}]] = -8,
    NoShmem[[= enum_label{"SBI_ERR_NO_SHMEM"}]] = -9,
    InvalidState[[= enum_label{"SBI_ERR_INVALID_STATE"}]] = -10,
    BadRange[[= enum_label{"SBI_ERR_BAD_RANGE"}]] = -11,
    Timeout[[= enum_label{"SBI_ERR_TIMEOUT"}]] = -12,
    Io[[= enum_label{"SBI_ERR_IO"}]] = -13,
    DeniedLocked[[= enum_label{"SBI_ERR_DENIED_LOCKED"}]] = -14,
};

// Two-register SBI return value (`a0` = error, `a1` = value) matching the
// RV64 LP64D C ABI directly so raw `ecall; ret` stubs need no register moves.
struct Ret {
    Error error;
    int64_t value;
};

static_assert(sizeof(Ret) == 16);
static_assert(alignof(Ret) == 8);
static_assert(offsetof(Ret, error) == 0);
static_assert(offsetof(Ret, value) == 8);
static_assert(std::is_standard_layout_v<Ret>);
static_assert(std::is_trivially_copyable_v<Ret>);
static_assert(std::has_unique_object_representations_v<Ret>);

template <typename T>
using Result = std::expected<T, Error>;

// Standard SBI extension IDs declared in `arch/sbi/decl.h`.
namespace eid {

inline constexpr uint64_t BASE = 0x10;
inline constexpr uint64_t TIME = 0x54494D45;
inline constexpr uint64_t IPI = 0x735049;
inline constexpr uint64_t RFNC = 0x52464E43;
inline constexpr uint64_t HSM = 0x48534D;
inline constexpr uint64_t SRST = 0x53525354;
inline constexpr uint64_t DBCN = 0x4442434E;
inline constexpr uint64_t FWFT = 0x46574654;

}  // namespace eid

struct SpecVersion {
    uint32_t major;
    uint32_t minor;
};

enum class[[= enum_format{}]] ResetType : uint32_t {
    Shutdown = 0,
    ColdReboot = 1,
    WarmReboot = 2,
};

enum class[[= enum_format{}]] ResetReason : uint32_t {
    NoReason = 0,
    SystemFailure = 1,
};

enum class[[= enum_format{}]] HartStatus : uint64_t {
    Started = 0,
    Stopped = 1,
    StartPending = 2,
    StopPending = 3,
    Suspended = 4,
    SuspendPending = 5,
    ResumePending = 6,
};

enum class[[= enum_format{}]] FwftFeature : uint32_t {
    MisalignedExcDeleg = 0,
    LandingPad = 1,
    ShadowStack = 2,
    DoubleTrap = 3,
    PteAdHwUpdating = 4,
    PointerMaskingPmlen = 5,
};

enum class[[= enum_bitmask{}]] FwftFlags : uint64_t {
    None = 0,
    Lock = 1ull << 0,
};

}  // namespace sbi
