#pragma once

// Immutable unopened path cursor (`Chan`).
//
// A `Chan` pairs an unopened `OwnedFid` with its `qid` and canonical absolute
// path. Because it is immutable after construction, callers may safely share a
// `RefPtr<Chan>` across threads, `cwd` references, and cloned `Namespace`
// mount tables. `open()` and `create()` clone the underlying fid before
// transitioning it, leaving the `Chan` itself reusable.

#include <cstdint>
#include <string_view>

#include "fs/filesystem.h"
#include "fs/open_file.h"
#include "fs/types.h"
#include "mm/heap.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {

class Chan : public RefCounted<Chan> {
public:
    ~Chan() noexcept = default;

    Chan(const Chan&) = delete;
    Chan& operator= (const Chan&) = delete;
    Chan(Chan&&) = delete;
    Chan& operator= (Chan&&) = delete;

    // Construct a `Chan` around an unopened `fid` at canonical absolute
    // `canonical_path`. Precondition: `fid` is non-empty and `canonical_path`
    // starts with '/'.
    [[nodiscard]] static RefPtr<Chan> make(OwnedFid&& fid,
                                           qid id,
                                           const PathBuf& canonical_path) noexcept;

    [[nodiscard]] Filesystem* filesystem() const noexcept {
        return m_fid.fs();
    }

    [[nodiscard]] RefPtr<Filesystem> fs_ref() const noexcept {
        return m_fid.fs_ref();
    }

    [[nodiscard]] FidId fid() const noexcept {
        return m_fid.id();
    }

    [[nodiscard]] qid qid_info() const noexcept {
        return m_qid;
    }

    [[nodiscard]] std::string_view path() const noexcept {
        return m_path.view();
    }

    [[nodiscard]] bool is_dir() const noexcept {
        return fs::is_dir(m_qid);
    }

    [[nodiscard]] Result<OwnedFid> clone_fid() const noexcept {
        return m_fid.clone();
    }

    [[nodiscard]] Result<stat_info> stat() const noexcept;
    [[nodiscard]] Result<void> wstat(const stat_update& update) const noexcept;
    [[nodiscard]] Result<void> remove() const noexcept;

    [[nodiscard]] Result<RefPtr<OpenFile>> open(OpenMode mode) const noexcept;
    [[nodiscard]] Result<RefPtr<OpenFile>> create(std::string_view name,
                                                  OpenMode mode,
                                                  Mode perm) const noexcept;

private:
    Chan(OwnedFid&& fid, qid id, const PathBuf& canonical_path) noexcept;

    OwnedFid m_fid;
    qid m_qid{};
    PathBuf m_path{};
};

static_assert(sizeof(Chan) <= heap::MAX_SIZE, "Chan must fit within kernel heap::MAX_SIZE");

}  // namespace fs
