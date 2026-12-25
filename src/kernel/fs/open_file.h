#pragma once

// Opened file/directory session handle (`OpenFile`).
//
// Owns an opened `OwnedFid`, its `OpenMode`, and a synchronized sequential
// cursor `m_offset`. Suitable for direct storage in a process fd table.
// When opened with `OpenMode::RemoveOnClose`, releasing the final reference
// attempts `remove()` on the underlying fid before clunking it.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "fs/filesystem.h"
#include "fs/lock.h"
#include "fs/types.h"
#include "mm/heap.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {

class OpenFile : public RefCounted<OpenFile> {
public:
    ~OpenFile() noexcept;

    OpenFile(const OpenFile&) = delete;
    OpenFile& operator= (const OpenFile&) = delete;
    OpenFile(OpenFile&&) = delete;
    OpenFile& operator= (OpenFile&&) = delete;

    // Wrap an already-opened `fid` in a reference-counted `OpenFile`.
    // Precondition: `fid` is non-empty and `is_valid_open_mode(mode)`.
    [[nodiscard]] static RefPtr<OpenFile> make(OwnedFid&& fid, qid id, OpenMode mode) noexcept;

    // Sequential read from `m_offset`, advancing `m_offset` by bytes read.
    // For stream files (`is_stream()`), bypasses `m_lock` and reads directly at
    // offset 0 without modifying `m_offset`.
    [[nodiscard]] Result<std::size_t> read(std::span<std::byte> out) noexcept;

    // Stateless positional read that does not inspect or update `m_offset`.
    // Returns `uapi::err::SPIPE` on stream files.
    [[nodiscard]] Result<std::size_t> pread(uint64_t offset, std::span<std::byte> out) noexcept;

    // Sequential write at `m_offset` (or atomic EOF for `OpenMode::Append`).
    // For stream files (`is_stream()`), bypasses `m_lock` and writes directly
    // at offset 0 without modifying `m_offset`.
    [[nodiscard]] Result<std::size_t> write(std::span<const std::byte> data) noexcept;

    // Stateless positional write that does not inspect or update `m_offset`.
    // Returns `uapi::err::SPIPE` on stream files.
    [[nodiscard]] Result<std::size_t> pwrite(uint64_t offset,
                                             std::span<const std::byte> data) noexcept;

    // Sequential directory read starting at entry index `m_offset`.
    [[nodiscard]] Result<std::size_t> read_dir(std::span<dir_entry> out) noexcept;

    // Reposition `m_offset` relative to `whence`, rejecting negative targets,
    // `target > max_offset`, or 64-bit unsigned overflow with `uapi::err::INVAL`,
    // and stream files with `uapi::err::SPIPE`.
    [[nodiscard]] Result<uint64_t>
        seek(int64_t delta,
             SeekWhence whence,
             uint64_t max_offset = std::numeric_limits<uint64_t>::max()) noexcept;

    [[nodiscard]] uint64_t tell() const noexcept;

    [[nodiscard]] Result<stat_info> stat() const noexcept;
    [[nodiscard]] Result<void> wstat(const stat_update& update) const noexcept;

    [[nodiscard]] qid qid_info() const noexcept {
        return m_qid;
    }

    [[nodiscard]] bool is_stream() const noexcept {
        return fs::is_stream(m_qid);
    }

    [[nodiscard]] OpenMode mode() const noexcept {
        return m_mode;
    }

private:
    OpenFile(OwnedFid&& fid, qid id, OpenMode mode) noexcept;

    OwnedFid m_fid;
    qid m_qid{};
    OpenMode m_mode = OpenMode::Read;
    mutable FsMutex m_lock{};
    uint64_t m_offset = 0;
};

static_assert(sizeof(OpenFile) <= heap::MAX_SIZE, "OpenFile must fit within kernel heap::MAX_SIZE");

}  // namespace fs
