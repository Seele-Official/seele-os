#pragma once

// Explicit Plan 9-style symmetric mount namespace (`Namespace`).
//
// A `Namespace` owns a root `Chan` and a table of `mount_head` entries keyed by
// `(Filesystem*, qid.path)` (Plan 9 `Mhead` semantics). Each `mount_head` holds
// an intrusive list of `mount_entry` items, keeping the structure ready for
// future union mounts while implementing `MountFlags::Replace` in Phase 1.
//
// `Namespace` does NOT own `cwd`: callers hold their own `RefPtr<Chan>` and
// pass it as an optional base for relative paths.
//
// Concurrency invariant: `m_lock` protects only the mount list pointers and
// is always released before calling any `Filesystem` method or dropping the
// final `RefPtr` to a `Chan`, `Filesystem`, or mount node.

#include <cstdint>
#include <string_view>

#include "fs/chan.h"
#include "fs/filesystem.h"
#include "fs/lock.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "mm/heap.h"
#include "util/list.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {

class Namespace : public RefCounted<Namespace> {
public:
    ~Namespace() noexcept;

    Namespace(const Namespace&) = delete;
    Namespace& operator= (const Namespace&) = delete;
    Namespace(Namespace&&) = delete;
    Namespace& operator= (Namespace&&) = delete;

    // Create a new namespace with `root_fs` attached symmetrically as "/".
    [[nodiscard]] static Result<RefPtr<Namespace>> make(RefPtr<Filesystem> root_fs) noexcept;

    // Deep-copy this namespace's mount table into an independent `Namespace`.
    [[nodiscard]] RefPtr<Namespace> clone() const noexcept;

    // Return a retained handle to the namespace's root `Chan`.
    [[nodiscard]] RefPtr<Chan> root() const noexcept;

    // Core path resolution and mount table primitives.
    [[nodiscard]] Result<RefPtr<Chan>> walk(const Chan& base, std::string_view path) const noexcept;
    [[nodiscard]] Result<RefPtr<Chan>> walk(std::string_view abs_path) const noexcept;

    [[nodiscard]] Result<void> mount(const Chan& base,
                                     std::string_view target_path,
                                     RefPtr<Filesystem> fs,
                                     MountFlags flags = MountFlags::Replace) noexcept;
    [[nodiscard]] Result<void> mount(std::string_view target_path,
                                     RefPtr<Filesystem> fs,
                                     MountFlags flags = MountFlags::Replace) noexcept;

    [[nodiscard]] Result<void> bind(const Chan& base,
                                    std::string_view src_path,
                                    std::string_view dst_path,
                                    MountFlags flags = MountFlags::Replace) noexcept;
    [[nodiscard]] Result<void> bind(std::string_view src_path,
                                    std::string_view dst_path,
                                    MountFlags flags = MountFlags::Replace) noexcept;

    // Detach the top-most mount at `target_path`. Open `Chan`/`OpenFile`
    // handles remain valid via reference counting. Returns `uapi::err::BUSY`
    // if any nested child mount exists beneath `target_path`.
    [[nodiscard]] Result<void> unmount(const Chan& base, std::string_view target_path) noexcept;
    [[nodiscard]] Result<void> unmount(std::string_view target_path) noexcept;

    // Path-based convenience operations built on `walk_internal()`.
    [[nodiscard]] Result<RefPtr<OpenFile>> open(const Chan& base,
                                                std::string_view path,
                                                OpenMode mode) const noexcept;
    [[nodiscard]] Result<RefPtr<OpenFile>> open(std::string_view abs_path,
                                                OpenMode mode) const noexcept;

    [[nodiscard]] Result<RefPtr<OpenFile>>
        create(const Chan& base, std::string_view path, OpenMode mode, Mode perm) const noexcept;
    [[nodiscard]] Result<RefPtr<OpenFile>> create(std::string_view abs_path,
                                                  OpenMode mode,
                                                  Mode perm) const noexcept;

    [[nodiscard]] Result<void> mkdir(const Chan& base,
                                     std::string_view path,
                                     Mode perm = Mode::DefaultDir) const noexcept;
    [[nodiscard]] Result<void> mkdir(std::string_view abs_path,
                                     Mode perm = Mode::DefaultDir) const noexcept;

    [[nodiscard]] Result<stat_info> stat(const Chan& base, std::string_view path) const noexcept;
    [[nodiscard]] Result<stat_info> stat(std::string_view abs_path) const noexcept;

    [[nodiscard]] Result<void> wstat(const Chan& base,
                                     std::string_view path,
                                     const stat_update& update) const noexcept;
    [[nodiscard]] Result<void> wstat(std::string_view abs_path,
                                     const stat_update& update) const noexcept;

    [[nodiscard]] Result<void> remove(const Chan& base, std::string_view path) const noexcept;
    [[nodiscard]] Result<void> remove(std::string_view abs_path) const noexcept;

private:
    static constexpr std::size_t MAX_MOUNT_HOPS = 16;

    struct mount_entry {
        IntrusiveLink<mount_entry> link{};
        RefPtr<Chan> target_root{};
        PathBuf mount_path{};
        MountFlags flags = MountFlags::Replace;
    };

    struct mount_head {
        IntrusiveLink<mount_head> link{};
        RefPtr<Filesystem> mp_fs{};
        uint64_t mp_qid_path = 0;
        IntrusiveList<mount_entry, &mount_entry::link> entries{};
    };

    static_assert(sizeof(mount_entry) <= heap::MAX_SIZE,
                  "mount_entry must fit within kernel heap::MAX_SIZE");
    static_assert(sizeof(mount_head) <= heap::MAX_SIZE,
                  "mount_head must fit within kernel heap::MAX_SIZE");

    struct mount_hop {
        RefPtr<Filesystem> mp_fs{};
        uint64_t mp_qid_path = 0;
    };

    struct walk_state {
        OwnedFid fid{};
        qid id{};
        PathBuf path{};
        mount_hop last_hop{};
    };

    explicit Namespace(RefPtr<Chan> root) noexcept;

    [[nodiscard]] mount_head* find_head_locked(const Filesystem* fs, uint64_t qid_path) noexcept;
    [[nodiscard]] const mount_head* find_head_locked(const Filesystem* fs,
                                                     uint64_t qid_path) const noexcept;
    [[nodiscard]] RefPtr<Chan> resolve_mount_locked(Filesystem* fs,
                                                    uint64_t qid_path,
                                                    std::string_view match_mount_path,
                                                    mount_hop* out_last_hop) const noexcept;
    [[nodiscard]] RefPtr<Chan> resolve_mount(Filesystem* fs,
                                             uint64_t qid_path,
                                             std::string_view match_mount_path,
                                             mount_hop* out_last_hop) const noexcept;
    [[nodiscard]] Result<void> install_mount(RefPtr<Filesystem> mp_fs,
                                             uint64_t mp_qid_path,
                                             const PathBuf& mount_path,
                                             RefPtr<Chan> target_root,
                                             MountFlags flags) noexcept;
    [[nodiscard]] Result<void> walk_segments(OwnedFid& cur_fid,
                                             qid& cur_qid,
                                             std::string_view raw_path,
                                             std::string_view match_mount_path,
                                             mount_hop* last_hop) const noexcept;
    [[nodiscard]] Result<walk_state> walk_internal(const Chan* base,
                                                   std::string_view path,
                                                   bool force_from_root,
                                                   bool record_last_hop) const noexcept;

    [[nodiscard]] Result<void> mount_impl(const Chan* base,
                                          std::string_view target_path,
                                          RefPtr<Filesystem> fs,
                                          MountFlags flags) noexcept;
    [[nodiscard]] Result<void> bind_impl(const Chan* base,
                                         std::string_view src_path,
                                         std::string_view dst_path,
                                         MountFlags flags) noexcept;
    [[nodiscard]] Result<void> unmount_impl(const Chan* base,
                                            std::string_view target_path) noexcept;
    [[nodiscard]] Result<RefPtr<OpenFile>> open_impl(const Chan* base,
                                                     std::string_view path,
                                                     OpenMode mode) const noexcept;
    [[nodiscard]] Result<RefPtr<OpenFile>> create_impl(const Chan* base,
                                                       std::string_view path,
                                                       OpenMode mode,
                                                       Mode perm) const noexcept;
    [[nodiscard]] Result<stat_info> stat_impl(const Chan* base,
                                              std::string_view path) const noexcept;
    [[nodiscard]] Result<void> wstat_impl(const Chan* base,
                                          std::string_view path,
                                          const stat_update& update) const noexcept;
    [[nodiscard]] Result<void> remove_impl(const Chan* base, std::string_view path) const noexcept;

    mutable FsMutex m_lock{};
    RefPtr<Chan> m_root{};
    IntrusiveList<mount_head, &mount_head::link> m_heads{};
};

static_assert(sizeof(Namespace) <= heap::MAX_SIZE,
              "Namespace must fit within kernel heap::MAX_SIZE");

}  // namespace fs
