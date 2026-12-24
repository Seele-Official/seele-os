#pragma once

// Core freestanding value types for the Plan 9-style symmetric VFS layer.
//
// All names, paths, metadata records, and handle IDs use fixed-capacity storage
// with no dynamic allocation, exceptions, or RTTI so the same headers build for
// both the host test harness and the RV64GC kernel.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "util/enum.h"
#include "util/fixed_string.h"

namespace fs {

inline constexpr std::size_t NAME_MAX = 64;
inline constexpr std::size_t PATH_MAX = 256;

using FidId = uint64_t;
inline constexpr FidId INVALID_FID = 0;

using NameBuf = FixedString<NAME_MAX>;
using PathBuf = FixedString<PATH_MAX>;

// Validate a single path component name (non-empty, bounded by NAME_MAX, not
// "." or "..", and containing neither '/' nor '\0').
[[nodiscard]] constexpr bool is_valid_name(std::string_view name) noexcept {
    if(name.empty() || name.size() > NAME_MAX || name == "." || name == "..") {
        return false;
    }
    for(char ch: name) {
        if(ch == '/' || ch == '\0') {
            return false;
        }
    }
    return true;
}

// Plan 9 qid type flags.
enum class[[= enum_bitmask{}]] QidType : uint8_t {
    File = 0x00,
    Excl = 0x20,
    Append = 0x40,
    Dir = 0x80,
};

// Unique server-side identity for a filesystem node.
struct qid {
    uint64_t path = 0;
    uint32_t version = 0;
    QidType type = QidType::File;

    [[nodiscard]] friend constexpr bool operator== (const qid&, const qid&) noexcept = default;
};

[[nodiscard]] constexpr bool is_dir(const qid& id) noexcept {
    return has_flag(id.type, QidType::Dir);
}

// Permission and node-type bits (Plan 9 DM* style).
enum class[[= enum_bitmask{}]] Mode : uint32_t {
    None = 0,
    PermMask = 0777U,
    DefaultFile = 0644U,
    DefaultDir = 0755U,
    Excl = 0x20000000U,
    Append = 0x40000000U,
    Dir = 0x80000000U,
};

[[nodiscard]] constexpr bool is_dir(Mode mode) noexcept {
    return has_flag(mode, Mode::Dir);
}

[[nodiscard]] constexpr Mode perm_bits(Mode mode) noexcept {
    return mode & Mode::PermMask;
}

// Access mode and modifier flags for opening or creating a file/directory.
enum class[[= enum_bitmask{}]] OpenMode : uint32_t {
    Read = 0,
    Write = 1,
    ReadWrite = 2,
    AccessMask = 0x3U,
    Trunc = 0x10U,
    Append = 0x20U,
    RemoveOnClose = 0x40U,
};

[[nodiscard]] constexpr OpenMode open_access(OpenMode mode) noexcept {
    return mode & OpenMode::AccessMask;
}

[[nodiscard]] constexpr bool can_read(OpenMode mode) noexcept {
    const OpenMode access = open_access(mode);
    return access == OpenMode::Read || access == OpenMode::ReadWrite;
}

[[nodiscard]] constexpr bool can_write(OpenMode mode) noexcept {
    const OpenMode access = open_access(mode);
    return access == OpenMode::Write || access == OpenMode::ReadWrite;
}

[[nodiscard]] constexpr bool is_valid_open_mode(OpenMode mode) noexcept {
    constexpr uint32_t VALID_MASK = static_cast<uint32_t>(
        OpenMode::AccessMask | OpenMode::Trunc | OpenMode::Append | OpenMode::RemoveOnClose);
    if((static_cast<uint32_t>(mode) & ~VALID_MASK) != 0U) {
        return false;
    }
    return open_access(mode) != OpenMode::AccessMask;
}

// Mount/bind semantics flags. Only `Replace` is implemented in Phase 1;
// `Before`, `After`, and `Create` are reserved for future union mounts.
enum class[[= enum_bitmask{}]] MountFlags : uint32_t {
    Replace = 0x0U,
    Before = 0x1U,
    After = 0x2U,
    Create = 0x4U,
};

// Reference origin for `OpenFile::seek()`.
enum class SeekWhence : uint8_t {
    Set = 0,
    Cur = 1,
    End = 2,
};

// Return payload of `Filesystem::attach()`.
struct attach_result {
    FidId fid = INVALID_FID;
    qid root_qid{};
};

// Metadata snapshot returned by `stat()` and `read_dir()`.
struct stat_info {
    qid id{};
    Mode mode = Mode::None;
    uint64_t length = 0;
    uint64_t mtime = 0;
    NameBuf name{};
};

using dir_entry = stat_info;

// Sparse metadata update passed to `wstat()`; disengaged fields stay unchanged.
struct stat_update {
    std::optional<NameBuf> name{};
    std::optional<Mode> mode{};
    std::optional<uint64_t> length{};
    std::optional<uint64_t> mtime{};
};

}  // namespace fs
