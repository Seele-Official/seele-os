#include "fs/open_file.h"

#include <limits>
#include <utility>

#include "uapi/syscall.h"
#include "util/assert.h"

namespace fs {

namespace {

[[nodiscard]] Result<uint64_t> apply_seek_delta(uint64_t base, int64_t delta) noexcept {
    if(delta >= 0) {
        const uint64_t mag = static_cast<uint64_t>(delta);
        if(mag > std::numeric_limits<uint64_t>::max() - base) {
            return std::unexpected(uapi::err::INVAL);
        }
        return base + mag;
    }
    const uint64_t mag = static_cast<uint64_t>(-(delta + 1)) + 1ULL;
    if(mag > base) {
        return std::unexpected(uapi::err::INVAL);
    }
    return base - mag;
}

}  // namespace

OpenFile::OpenFile(OwnedFid&& fid, qid id, OpenMode mode) noexcept :
    m_fid(std::move(fid)), m_qid(id), m_mode(mode) {}

OpenFile::~OpenFile() noexcept {
    if(m_fid && has_flag(m_mode, OpenMode::RemoveOnClose)) {
        (void)m_fid.fs()->remove(m_fid.token());
    }
}

RefPtr<OpenFile> OpenFile::make(OwnedFid&& fid, qid id, OpenMode mode) noexcept {
    SEELE_ASSERT(fid, "OpenFile::make() with empty fid");
    SEELE_ASSERT(is_valid_open_mode(mode), "OpenFile::make() with invalid OpenMode");
    return RefPtr<OpenFile>::adopt(new OpenFile(std::move(fid), id, mode));
}

Result<std::size_t> OpenFile::read(std::span<std::byte> out) noexcept {
    if(!can_read(m_mode)) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_dir(m_qid)) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(fs::is_stream(m_qid)) {
        return m_fid.fs()->read(m_fid.token(), 0, out);
    }
    LockGuard guard{m_lock};
    const std::size_t n = SEELE_TRY(m_fid.fs()->read(m_fid.token(), m_offset, out));
    m_offset += n;
    return n;
}

Result<std::size_t> OpenFile::pread(uint64_t offset, std::span<std::byte> out) noexcept {
    if(!can_read(m_mode)) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_dir(m_qid)) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(fs::is_stream(m_qid)) {
        return std::unexpected(uapi::err::SPIPE);
    }
    return m_fid.fs()->read(m_fid.token(), offset, out);
}

Result<std::size_t> OpenFile::write(std::span<const std::byte> data) noexcept {
    if(!can_write(m_mode)) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_dir(m_qid)) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(fs::is_stream(m_qid)) {
        return m_fid.fs()->write(m_fid.token(), 0, data);
    }
    LockGuard guard{m_lock};
    const std::size_t n = SEELE_TRY(m_fid.fs()->write(m_fid.token(), m_offset, data));
    if(has_flag(m_mode, OpenMode::Append)) {
        if(auto st = m_fid.fs()->stat(m_fid.token()); st) {
            m_offset = st->length;
        } else {
            m_offset += n;
        }
    } else {
        m_offset += n;
    }
    return n;
}

Result<std::size_t> OpenFile::pwrite(uint64_t offset, std::span<const std::byte> data) noexcept {
    if(!can_write(m_mode)) {
        return std::unexpected(uapi::err::BADF);
    }
    if(is_dir(m_qid)) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(fs::is_stream(m_qid)) {
        return std::unexpected(uapi::err::SPIPE);
    }
    return m_fid.fs()->write(m_fid.token(), offset, data);
}

Result<std::size_t> OpenFile::read_dir(std::span<dir_entry> out) noexcept {
    if(!can_read(m_mode)) {
        return std::unexpected(uapi::err::BADF);
    }
    if(!is_dir(m_qid)) {
        return std::unexpected(uapi::err::NOTDIR);
    }
    LockGuard guard{m_lock};
    const std::size_t n = SEELE_TRY(m_fid.fs()->read_dir(m_fid.token(), m_offset, out));
    m_offset += n;
    return n;
}

Result<uint64_t> OpenFile::seek(int64_t delta, SeekWhence whence, uint64_t max_offset) noexcept {
    if(fs::is_stream(m_qid)) {
        return std::unexpected(uapi::err::SPIPE);
    }
    LockGuard guard{m_lock};
    uint64_t target = 0;
    switch(whence) {
        case SeekWhence::Set:
            if(delta < 0) {
                return std::unexpected(uapi::err::INVAL);
            }
            target = static_cast<uint64_t>(delta);
            break;
        case SeekWhence::Cur: target = SEELE_TRY(apply_seek_delta(m_offset, delta)); break;
        case SeekWhence::End: {
            const stat_info st = SEELE_TRY(m_fid.fs()->stat(m_fid.token()));
            target = SEELE_TRY(apply_seek_delta(st.length, delta));
            break;
        }
        default: SEELE_ASSERT(false, "OpenFile::seek() invalid SeekWhence");
    }
    if(target > max_offset) {
        return std::unexpected(uapi::err::INVAL);
    }
    m_offset = target;
    return target;
}

uint64_t OpenFile::tell() const noexcept {
    LockGuard guard{m_lock};
    return m_offset;
}

Result<stat_info> OpenFile::stat() const noexcept {
    return m_fid.fs()->stat(m_fid.token());
}

Result<void> OpenFile::wstat(const stat_update& update) const noexcept {
    return m_fid.fs()->wstat(m_fid.token(), update);
}

}  // namespace fs
