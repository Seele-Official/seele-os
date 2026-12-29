#pragma once

// Core freestanding value types for the Plan 9-style symmetric VFS layer.
//
// All names, paths, metadata records, and handle tokens use fixed-capacity storage
// with no dynamic allocation, exceptions, or RTTI so the same headers build for
// both the host test harness and the RV64GC kernel.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>

#include "uapi/syscall.h"
#include "util/enum.h"
#include "util/fixed_string.h"
#include "util/path.h"
#include "util/result.h"

namespace fs {

inline constexpr std::size_t NAME_MAX = 64;
inline constexpr std::size_t PATH_MAX = 256;

namespace detail {

template <typename T, std::size_t Size>
concept fid_token_value =
    std::is_trivially_copyable_v<T> && sizeof(T) == Size &&
    ((std::is_pointer_v<T> && !std::is_function_v<std::remove_pointer_t<T>>) ||
     (!std::is_pointer_v<T> && std::has_unique_object_representations_v<T>));

}  // namespace detail

// Opaque 8-byte backend-owned handle token (`std::byte` storage avoids
// pointer-to-integer provenance loss and union strict-aliasing UB).
// No bit pattern is reserved globally; each `Filesystem` owns the full
// 64-bit value space.
class alignas(8) FidToken {
public:
    static constexpr std::size_t SIZE = 8;

    constexpr FidToken() noexcept = default;

    [[nodiscard]] constexpr bool operator== (const FidToken&) const noexcept = default;

    template <typename T>
        requires detail::fid_token_value<T, SIZE>
    [[nodiscard]] static constexpr FidToken from(T value) noexcept {
        FidToken out{};
        out.m_bytes = std::bit_cast<std::array<std::byte, SIZE>>(value);
        return out;
    }

    template <typename T>
        requires detail::fid_token_value<T, SIZE>
    [[nodiscard]] constexpr T as() const noexcept {
        return std::bit_cast<T>(m_bytes);
    }

private:
    std::array<std::byte, SIZE> m_bytes{};
};

static_assert(sizeof(FidToken) == FidToken::SIZE);
static_assert(alignof(FidToken) == 8);
static_assert(sizeof(void*) == sizeof(FidToken));
static_assert(std::is_trivially_copyable_v<FidToken>);
static_assert(std::is_standard_layout_v<FidToken>);

using NameBuf = FixedString<NAME_MAX>;
using PathBuf = FixedString<PATH_MAX>;

// Map a generic `PathError` from `util/path.h` to the VFS errno boundary.
[[nodiscard]] constexpr int64_t to_vfs_error(PathError err) noexcept {
    switch(err) {
        case PathError::Empty:
        case PathError::EmbeddedNul:
        case PathError::InvalidName: return uapi::err::INVAL;
        case PathError::SegmentTooLong:
        case PathError::PathTooLong: return uapi::err::NAMETOOLONG;
    }
    return uapi::err::INVAL;
}

// Resolve `input` lexically against absolute `base_abs` with VFS `NAME_MAX` /
// `PATH_MAX` limits and errno mapping.
[[nodiscard]] inline Result<BasicPath<PATH_MAX>> resolve_path(PathView base_abs,
                                                              PathView input) noexcept {
    return BasicPath<PATH_MAX>::resolve(base_abs, input, NAME_MAX).transform_error(to_vfs_error);
}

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
    Stream = 0x10,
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

[[nodiscard]] constexpr bool is_stream(const qid& id) noexcept {
    return has_flag(id.type, QidType::Stream);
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
    FidToken token{};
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

// Parity checks against UAPI wire constants and layouts.
static_assert(NAME_MAX == uapi::NAME_MAX);
static_assert(PATH_MAX == uapi::PATH_MAX);

static_assert(static_cast<uint8_t>(QidType::File) == uapi::QID_FILE);
static_assert(static_cast<uint8_t>(QidType::Stream) == uapi::QID_STREAM);
static_assert(static_cast<uint8_t>(QidType::Excl) == uapi::QID_EXCL);
static_assert(static_cast<uint8_t>(QidType::Append) == uapi::QID_APPEND);
static_assert(static_cast<uint8_t>(QidType::Dir) == uapi::QID_DIR);

static_assert(static_cast<uint32_t>(OpenMode::Read) == uapi::O_RDONLY);
static_assert(static_cast<uint32_t>(OpenMode::Write) == uapi::O_WRONLY);
static_assert(static_cast<uint32_t>(OpenMode::ReadWrite) == uapi::O_RDWR);
static_assert(static_cast<uint32_t>(OpenMode::AccessMask) == uapi::O_ACCMODE);
static_assert(static_cast<uint32_t>(OpenMode::Trunc) == uapi::O_TRUNC);
static_assert(static_cast<uint32_t>(OpenMode::Append) == uapi::O_APPEND);
static_assert(static_cast<uint32_t>(OpenMode::RemoveOnClose) == uapi::O_RMCLOSE);

static_assert(static_cast<uint32_t>(SeekWhence::Set) == uapi::SEEK_SET);
static_assert(static_cast<uint32_t>(SeekWhence::Cur) == uapi::SEEK_CUR);
static_assert(static_cast<uint32_t>(SeekWhence::End) == uapi::SEEK_END);

static_assert(static_cast<uint32_t>(Mode::PermMask) == uapi::MODE_PERM_MASK);
static_assert(static_cast<uint32_t>(Mode::DefaultFile) == uapi::MODE_DEFAULT_FILE);
static_assert(static_cast<uint32_t>(Mode::DefaultDir) == uapi::MODE_DEFAULT_DIR);
static_assert(static_cast<uint32_t>(Mode::Excl) == uapi::MODE_EXCL);
static_assert(static_cast<uint32_t>(Mode::Append) == uapi::MODE_APPEND);
static_assert(static_cast<uint32_t>(Mode::Dir) == uapi::MODE_DIR);

static_assert(sizeof(uapi::qid) == sizeof(qid));
static_assert(alignof(uapi::qid) == alignof(qid));
static_assert(sizeof(uapi::stat_info) == 112);
static_assert(std::is_standard_layout_v<uapi::stat_info>);
static_assert(sizeof(uapi::stat_info::name) == NAME_MAX + 1);
static_assert(offsetof(uapi::stat_info, id) == 0);
static_assert(offsetof(uapi::stat_info, mode) == 16);
static_assert(offsetof(uapi::stat_info, length) == 24);
static_assert(offsetof(uapi::stat_info, mtime) == 32);
static_assert(offsetof(uapi::stat_info, name) == 40);

}  // namespace fs
