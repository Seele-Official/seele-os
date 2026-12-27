#pragma once

// 9P-aligned filesystem provider interface (`Filesystem`) and move-only RAII
// handle wrapper (`OwnedFid`).
//
// Each concrete filesystem represents a mounted tree or device service behind
// opaque 8-byte `FidToken` handles. Each backend owns the representation stored
// inside a `FidToken` (direct pointer, slot/generation pair, wire ID, etc.).
//
// Handle precondition: callers (`Namespace`, `Chan`, `OpenFile`) must pass live
// `FidToken`s issued by `this` `Filesystem` instance in the required
// unopened/opened state. Pointer-backed backends (such as `MemFs`) may store
// direct pointers in `FidToken` and enforce state/ownership invariants via
// `SEELE_ASSERT` (passing foreign or already-clunked tokens is UB / assertion
// failure), while slot/protocol-backed backends (such as `DevFs`) may validate
// token slots and return `uapi::err::BADF` / `uapi::err::INVAL` on non-`clunk`
// operations.
//
// Lifetime invariant: `OwnedFid` holds a `RefPtr<Filesystem>` alongside its
// `FidToken` and always invokes `clunk(token)` before dropping the filesystem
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

namespace fs {

class Filesystem : public RefCounted<Filesystem> {
public:
    virtual ~Filesystem() noexcept = default;

    // Attach to the root of this filesystem, returning a fresh unopened fid
    // token and its root qid.
    [[nodiscard]] virtual Result<attach_result> attach() noexcept = 0;

    // Clone an unopened `token` into a new independent unopened fid token
    // pointing at the same node.
    [[nodiscard]] virtual Result<FidToken> clone(FidToken token) noexcept = 0;

    // Advance unopened `token` in place to direct child `name`. On error,
    // `token` remains bound to its previous node.
    [[nodiscard]] virtual Result<qid> walk_one(FidToken token, std::string_view name) noexcept = 0;

    // Walk multiple path components in order on unopened `token`. Providers may
    // override this to batch remote or locked traversal. On error, `token` may
    // remain at the last successfully reached component or its original node
    // depending on the override; callers must clunk `token` on failure.
    [[nodiscard]] virtual Result<qid> walk(FidToken token,
                                           std::span<const std::string_view> names) noexcept {
        SEELE_ASSERT(!names.empty(), "Filesystem::walk() with empty names");
        qid last{};
        for(std::string_view name: names) {
            last = SEELE_TRY(walk_one(token, name));
        }
        return last;
    }

    // Transition unopened `token` into an opened handle using `mode`.
    [[nodiscard]] virtual Result<qid> open(FidToken token, OpenMode mode) noexcept = 0;

    // Create child `name` with permission/type `perm` inside unopened
    // directory `dir_token`, transitioning `dir_token` in place into an opened
    // handle on the new entry. On error, `dir_token` remains an unopened handle
    // on the directory.
    [[nodiscard]] virtual Result<qid>
        create(FidToken dir_token, std::string_view name, OpenMode mode, Mode perm) noexcept = 0;

    // Read up to `out.size()` bytes from opened file `token` at explicit
    // `offset` (stream devices may ignore `offset`).
    [[nodiscard]] virtual Result<std::size_t> read(FidToken token,
                                                   uint64_t offset,
                                                   std::span<std::byte> out) noexcept = 0;

    // Write up to `data.size()` bytes to opened file `token` at explicit
    // `offset` (stream devices may ignore `offset`; `OpenMode::Append` writes
    // at EOF).
    [[nodiscard]] virtual Result<std::size_t> write(FidToken token,
                                                    uint64_t offset,
                                                    std::span<const std::byte> data) noexcept = 0;

    // Read up to `out.size()` directory entries from opened directory `token`
    // starting at entry index `offset`.
    [[nodiscard]] virtual Result<std::size_t> read_dir(FidToken token,
                                                       uint64_t offset,
                                                       std::span<dir_entry> out) noexcept = 0;

    // Return metadata snapshot for `token` (opened or unopened).
    [[nodiscard]] virtual Result<stat_info> stat(FidToken token) noexcept = 0;

    // Atomically apply all engaged fields of `update` (metadata, truncate, or
    // same-directory rename) to `token`, or leave state unchanged on error.
    [[nodiscard]] virtual Result<void> wstat(FidToken token,
                                             const stat_update& update) noexcept = 0;

    // Remove the node referenced by `token` from its parent directory. Does NOT
    // clunk `token`; callers release the fid separately via `clunk()`.
    [[nodiscard]] virtual Result<void> remove(FidToken token) noexcept = 0;

    // Release an active fid token previously returned by attach() or clone() on
    // this filesystem. Passing an invalid, foreign, unknown, or already-clunked
    // token is a caller contract violation (UB or `SEELE_ASSERT` depending on
    // backend representation).
    virtual void clunk(FidToken token) noexcept = 0;
};

// Move-only RAII owner for a `(RefPtr<Filesystem>, FidToken)` pair.
// Engagement is tracked solely by `m_fs != nullptr`, leaving the full 64-bit
// `FidToken` value space available to backends.
class OwnedFid {
public:
    constexpr OwnedFid() noexcept = default;

    // Wrap an active `(fs, token)` pair issued by `fs`. Precondition: `fs != nullptr`.
    OwnedFid(RefPtr<Filesystem> fs, FidToken token) noexcept : m_fs(std::move(fs)), m_token(token) {
        SEELE_ASSERT(m_fs != nullptr, "OwnedFid requires non-null Filesystem");
    }

    OwnedFid(const OwnedFid&) = delete;
    OwnedFid& operator= (const OwnedFid&) = delete;

    OwnedFid(OwnedFid&& other) noexcept :
        m_fs(std::move(other.m_fs)), m_token(std::exchange(other.m_token, FidToken{})) {}

    OwnedFid& operator= (OwnedFid&& other) noexcept {
        if(this != &other) {
            reset();
            m_fs = std::move(other.m_fs);
            m_token = std::exchange(other.m_token, FidToken{});
        }
        return *this;
    }

    ~OwnedFid() noexcept {
        reset();
    }

    void reset() noexcept {
        RefPtr<Filesystem> owner = std::move(m_fs);
        const FidToken token = std::exchange(m_token, FidToken{});
        if(owner) {
            owner->clunk(token);
        }
    }

    [[nodiscard]] Result<OwnedFid> clone() const noexcept {
        SEELE_ASSERT(m_fs != nullptr, "OwnedFid::clone() on empty handle");
        const FidToken next = SEELE_TRY(m_fs->clone(m_token));
        return OwnedFid{m_fs, next};
    }

    [[nodiscard]] Filesystem* fs() const noexcept {
        return m_fs.get();
    }

    [[nodiscard]] RefPtr<Filesystem> fs_ref() const noexcept {
        return m_fs;
    }

    [[nodiscard]] FidToken token() const noexcept {
        SEELE_ASSERT(m_fs != nullptr, "OwnedFid::token() on empty handle");
        return m_token;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return static_cast<bool>(m_fs);
    }

private:
    RefPtr<Filesystem> m_fs{};
    FidToken m_token{};
};

static_assert(sizeof(OwnedFid) == sizeof(FidToken) + sizeof(RefPtr<Filesystem>));

}  // namespace fs
