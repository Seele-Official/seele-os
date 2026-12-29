#pragma once

// FAT12/FAT16/FAT32 VFS backend (`fs::FatFs`) built on Elm Chan's FatFs.
//
// Implements the Plan 9-aligned `fs::Filesystem` interface over any
// 512-byte-sector `dev::BlockDevice`.
//
// Ownership and lifetime:
//   - `FatFs` borrows `dev::BlockDevice&` for the lifetime of the mounted
//     instance; callers must keep the block device alive until the final
//     `RefPtr<FatFs>` (and every `OwnedFid` referencing it) is released.
//   - Each mounted `FatFs` claims one logical drive slot (`FF_VOLUMES = 8`) and
//     releases it on unmount (`~FatFs()`).
//
// Native FAT semantics:
//   - `qid.path` is deterministic from canonical ASCII-uppercased path via
//     64-bit FNV-1a (`/` = 1, non-root >= 2, `version = 0`), giving empty FAT
//     directories (which share cluster 0 on disk) distinct mountpoint IDs.
//   - Multiple concurrent read-only opens of the same file are allowed; any
//     conflicting writable open, truncate, rename, or remove against an open
//     handle returns `uapi::err::BUSY`.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "dev/block_device.h"
#include "fs/filesystem.h"
#include "fs/lock.h"
#include "fs/types.h"
#include "mm/heap.h"
#include "util/list.h"
#include "util/path.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {

// FAT sub-type selection for `FatFs::format()`.
// Strict `Fat32` requires > 65525 clusters (~33 MiB minimum at 512 B sectors).
enum class FatFormatType : uint8_t {
    Auto = 0,
    Fat = 1,
    Fat32 = 2,
};

struct fat_format_opts {
    FatFormatType type = FatFormatType::Auto;
    uint32_t cluster_size = 0;  // bytes (0 = FatFs auto-selection)
    std::string_view label{};   // optional ASCII volume label (<= 11 chars)
};

class FatFs final : public Filesystem {
public:
    ~FatFs() noexcept override;

    FatFs(const FatFs&) = delete;
    FatFs& operator= (const FatFs&) = delete;
    FatFs(FatFs&&) = delete;
    FatFs& operator= (FatFs&&) = delete;

    // Deterministic 64-bit FNV-1a qid from canonical ASCII-uppercased path
    // (`/` -> 1, non-root -> >= 2, `version = 0`).
    [[nodiscard]] static constexpr qid make_qid(PathView path, bool is_dir) noexcept {
        if(path == "/") {
            return qid{.path = 1, .version = 0, .type = QidType::Dir};
        }
        uint64_t hash = 14695981039346656037ULL;
        for(char ch: path.view()) {
            const char upper = (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - ('a' - 'A')) : ch;
            hash = (hash ^ static_cast<uint8_t>(upper)) * 1099511628211ULL;
        }
        return qid{
            .path = hash < 2 ? hash + 2 : hash,
            .version = 0,
            .type = is_dir ? QidType::Dir : QidType::File,
        };
    }

    // Format `dev` with an SFD (unpartitioned) FAT volume and optional label,
    // then flush `dev`. Requires a writable 512-byte-sector block device.
    [[nodiscard]] static Result<void> format(dev::BlockDevice& dev,
                                             const fat_format_opts& opts = {}) noexcept;

    // Mount an existing FAT volume on `dev`. Claims one volume slot until the
    // returned `FatFs` is destroyed.
    [[nodiscard]] static Result<RefPtr<FatFs>> mount(dev::BlockDevice& dev) noexcept;

    [[nodiscard]] Result<attach_result> attach() noexcept override;
    [[nodiscard]] Result<FidToken> clone(FidToken token) noexcept override;
    [[nodiscard]] Result<qid> walk_one(FidToken token, std::string_view name) noexcept override;
    [[nodiscard]] Result<qid> open(FidToken token, OpenMode mode) noexcept override;
    [[nodiscard]] Result<qid> create(FidToken dir_token,
                                     std::string_view name,
                                     OpenMode mode,
                                     Mode perm) noexcept override;
    [[nodiscard]] Result<std::size_t> read(FidToken token,
                                           uint64_t offset,
                                           std::span<std::byte> out) noexcept override;
    [[nodiscard]] Result<std::size_t> write(FidToken token,
                                            uint64_t offset,
                                            std::span<const std::byte> data) noexcept override;
    [[nodiscard]] Result<std::size_t> read_dir(FidToken token,
                                               uint64_t offset,
                                               std::span<dir_entry> out) noexcept override;
    [[nodiscard]] Result<stat_info> stat(FidToken token) noexcept override;
    [[nodiscard]] Result<void> wstat(FidToken token, const stat_update& update) noexcept override;
    [[nodiscard]] Result<void> remove(FidToken token) noexcept override;
    void clunk(FidToken token) noexcept override;

private:
    struct VolumeState;
    struct FileState;

    struct FatFid {
        IntrusiveLink<FatFid> link{};
        FatFs* owner = nullptr;
        BasicPath<PATH_MAX> path{};
        qid id{};
        bool is_dir = false;
        bool is_open = false;
        OpenMode open_mode = OpenMode::Read;
        FileState* fil = nullptr;
    };

    static_assert(sizeof(FatFid) <= heap::MAX_SIZE,
                  "FatFs::FatFid must fit within kernel heap::MAX_SIZE");

    FatFs(dev::BlockDevice& dev, uint8_t pdrv, VolumeState* vol) noexcept :
        m_dev(&dev), m_pdrv(pdrv), m_vol(vol) {}

    [[nodiscard]] static Result<FileState*> open_fil(const char* path, uint8_t flags) noexcept;

    [[nodiscard]] static constexpr bool is_writable_mode(OpenMode mode) noexcept {
        return can_write(mode) || has_flag(mode, OpenMode::Trunc);
    }

    [[nodiscard]] static constexpr Result<void> require(bool ok, int64_t err) noexcept {
        if(ok) {
            return {};
        }
        return std::unexpected(err);
    }

    [[nodiscard]] static FixedString<PATH_MAX + 2> fpath(uint8_t pdrv,
                                                         std::string_view suffix = {}) noexcept;

    [[nodiscard]] static Result<BasicPath<PATH_MAX>> join_name(PathView base,
                                                               std::string_view name) noexcept;

    [[nodiscard]] FatFid& resolve_fid_locked(FidToken token) noexcept;

    [[nodiscard]] bool has_other_open_locked(const FatFid* exclude,
                                             PathView target_path,
                                             bool include_subtree,
                                             bool writable_only = false) const noexcept;

    void rename_fids_locked(PathView old_path, const BasicPath<PATH_MAX>& new_path) noexcept;

    mutable FsMutex m_lock{};
    dev::BlockDevice* m_dev = nullptr;
    uint8_t m_pdrv = 0;
    VolumeState* m_vol = nullptr;
    IntrusiveList<FatFid, &FatFid::link> m_fids{};
};

static_assert(sizeof(FatFs) <= heap::MAX_SIZE, "FatFs must fit within kernel heap::MAX_SIZE");

}  // namespace fs
