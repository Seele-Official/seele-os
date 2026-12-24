#pragma once

// 9P-aligned filesystem provider interface (`Filesystem`) and move-only RAII
// handle wrapper (`OwnedFid`).
//
// Each concrete filesystem represents a mounted tree or device service behind
// opaque `FidId` handles. Static/device filesystems may encode node IDs
// directly inside `FidId` with zero per-fid heap allocation.
//
// Lifetime invariant: `OwnedFid` holds a `RefPtr<Filesystem>` alongside its
// `FidId` and always invokes `clunk(fid)` before dropping the filesystem
// reference.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "fs/types.h"
#include "util/assert.h"
#include "util/ref_ptr.h"
#include "util/result.h"
#include "util/unique_resource.h"

namespace fs {

class Filesystem : public RefCounted<Filesystem> {
public:
    virtual ~Filesystem() noexcept = default;

    // Attach to the root of this filesystem, returning a fresh unopened fid and
    // its root qid.
    [[nodiscard]] virtual Result<attach_result> attach() noexcept = 0;

    // Clone an unopened `fid` into a new independent unopened fid pointing at
    // the same node.
    [[nodiscard]] virtual Result<FidId> clone(FidId fid) noexcept = 0;

    // Advance unopened `fid` in place to direct child `name`. On error, `fid`
    // remains bound to its previous node.
    [[nodiscard]] virtual Result<qid> walk_one(FidId fid, std::string_view name) noexcept = 0;

    // Walk multiple path components in order on unopened `fid`. Providers may
    // override this to batch remote or locked traversal. On error, `fid` may
    // remain at the last successfully reached component or its original node
    // depending on the override; callers must clunk `fid` on failure.
    [[nodiscard]] virtual Result<qid> walk(FidId fid,
                                           std::span<const std::string_view> names) noexcept {
        SEELE_ASSERT(!names.empty(), "Filesystem::walk() with empty names");
        qid last{};
        for(std::string_view name: names) {
            last = SEELE_TRY(walk_one(fid, name));
        }
        return last;
    }

    // Transition unopened `fid` into an opened handle using `mode`.
    [[nodiscard]] virtual Result<qid> open(FidId fid, OpenMode mode) noexcept = 0;

    // Create child `name` with permission/type `perm` inside unopened
    // directory `dir_fid`, transitioning `dir_fid` in place into an opened
    // handle on the new entry. On error, `dir_fid` remains an unopened handle
    // on the directory.
    [[nodiscard]] virtual Result<qid>
        create(FidId dir_fid, std::string_view name, OpenMode mode, Mode perm) noexcept = 0;

    // Read up to `out.size()` bytes from opened file `fid` at explicit
    // `offset` (stream devices may ignore `offset`).
    [[nodiscard]] virtual Result<std::size_t> read(FidId fid,
                                                   uint64_t offset,
                                                   std::span<std::byte> out) noexcept = 0;

    // Write up to `data.size()` bytes to opened file `fid` at explicit `offset`
    // (stream devices may ignore `offset`; `OpenMode::Append` writes at EOF).
    [[nodiscard]] virtual Result<std::size_t> write(FidId fid,
                                                    uint64_t offset,
                                                    std::span<const std::byte> data) noexcept = 0;

    // Read up to `out.size()` directory entries from opened directory `fid`
    // starting at entry index `offset`.
    [[nodiscard]] virtual Result<std::size_t> read_dir(FidId fid,
                                                       uint64_t offset,
                                                       std::span<dir_entry> out) noexcept = 0;

    // Return metadata snapshot for `fid` (opened or unopened).
    [[nodiscard]] virtual Result<stat_info> stat(FidId fid) noexcept = 0;

    // Atomically apply all engaged fields of `update` (metadata, truncate, or
    // same-directory rename) to `fid`, or leave state unchanged on error.
    [[nodiscard]] virtual Result<void> wstat(FidId fid, const stat_update& update) noexcept = 0;

    // Remove the node referenced by `fid` from its parent directory. Does NOT
    // clunk `fid`; callers release the fid separately via `clunk()`.
    [[nodiscard]] virtual Result<void> remove(FidId fid) noexcept = 0;

    // Release `fid`. Must be a no-op for `INVALID_FID`.
    virtual void clunk(FidId fid) noexcept = 0;
};

// Deleter for `OwnedFid` backed by `UniqueResource`. Moves the owning
// `RefPtr<Filesystem>` out before calling `clunk()` so the filesystem stays
// alive during `clunk()` and explicit `reset()` releases the reference right away.
struct FidDeleter {
    RefPtr<Filesystem> fs{};

    void operator() (FidId fid) noexcept {
        RefPtr<Filesystem> owner = std::move(this->fs);
        if(owner && fid != INVALID_FID) {
            owner->clunk(fid);
        }
    }
};

// Move-only RAII owner for a `(RefPtr<Filesystem>, FidId)` pair.
class OwnedFid {
public:
    constexpr OwnedFid() noexcept = default;

    // Wrap a valid `(fs, fid)` pair. Precondition: `fs != nullptr` and
    // `fid != INVALID_FID`.
    OwnedFid(RefPtr<Filesystem> fs, FidId fid) noexcept :
        m_handle(make_handle(std::move(fs), fid)) {}

    OwnedFid(const OwnedFid&) = delete;
    OwnedFid& operator= (const OwnedFid&) = delete;

    OwnedFid(OwnedFid&&) noexcept = default;
    OwnedFid& operator= (OwnedFid&&) noexcept = default;
    ~OwnedFid() noexcept = default;

    void reset() noexcept {
        m_handle.reset();
    }

    [[nodiscard]] Result<OwnedFid> clone() const noexcept {
        const RefPtr<Filesystem>& owner = m_handle.get_deleter().fs;
        const FidId fid = m_handle.get();
        SEELE_ASSERT(owner && fid != INVALID_FID, "OwnedFid::clone() on empty handle");
        const FidId next = SEELE_TRY(owner->clone(fid));
        return OwnedFid{owner, next};
    }

    [[nodiscard]] Filesystem* fs() const noexcept {
        return m_handle.get_deleter().fs.get();
    }

    [[nodiscard]] RefPtr<Filesystem> fs_ref() const noexcept {
        return m_handle.get_deleter().fs;
    }

    [[nodiscard]] FidId id() const noexcept {
        return m_handle.get();
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return static_cast<bool>(m_handle);
    }

private:
    using Handle = UniqueResource<FidId, FidDeleter, INVALID_FID>;

    [[nodiscard]] static Handle make_handle(RefPtr<Filesystem> fs, FidId fid) noexcept {
        SEELE_ASSERT(fs && fid != INVALID_FID, "OwnedFid requires valid fs and fid");
        return Handle{fid, FidDeleter{std::move(fs)}};
    }

    Handle m_handle{};
};

static_assert(sizeof(OwnedFid) == sizeof(FidId) + sizeof(RefPtr<Filesystem>));

}  // namespace fs
