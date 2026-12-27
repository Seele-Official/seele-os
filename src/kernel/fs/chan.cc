#include "fs/chan.h"

#include <utility>

#include "uapi/syscall.h"
#include "util/assert.h"

namespace fs {

Chan::Chan(OwnedFid&& fid, qid id, const PathBuf& canonical_path) noexcept :
    m_fid(std::move(fid)), m_qid(id), m_path(canonical_path) {}

RefPtr<Chan> Chan::make(OwnedFid&& fid, qid id, const PathBuf& canonical_path) noexcept {
    SEELE_ASSERT(fid, "Chan::make() with empty fid");
    SEELE_ASSERT(!canonical_path.empty() && canonical_path.view()[0] == '/',
                 "Chan::make() requires absolute canonical_path");
    return RefPtr<Chan>::adopt(new Chan(std::move(fid), id, canonical_path));
}

Result<stat_info> Chan::stat() const noexcept {
    return m_fid.fs()->stat(m_fid.token());
}

Result<void> Chan::wstat(const stat_update& update) const noexcept {
    return m_fid.fs()->wstat(m_fid.token(), update);
}

Result<void> Chan::remove() const noexcept {
    return m_fid.fs()->remove(m_fid.token());
}

Result<RefPtr<OpenFile>> Chan::open(OpenMode mode) const noexcept {
    if(!is_valid_open_mode(mode)) {
        return std::unexpected(uapi::err::INVAL);
    }
    OwnedFid cloned = SEELE_TRY(m_fid.clone());
    const qid opened_qid = SEELE_TRY(cloned.fs()->open(cloned.token(), mode));
    return OpenFile::make(std::move(cloned), opened_qid, mode);
}

Result<RefPtr<OpenFile>> Chan::create(std::string_view name,
                                      OpenMode mode,
                                      Mode perm) const noexcept {
    if(!is_valid_open_mode(mode)) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(!fs::is_dir(m_qid)) {
        return std::unexpected(uapi::err::NOTDIR);
    }
    if(name.size() > NAME_MAX) {
        return std::unexpected(uapi::err::NAMETOOLONG);
    }
    if(!is_valid_name(name)) {
        return std::unexpected(uapi::err::INVAL);
    }
    OwnedFid cloned = SEELE_TRY(m_fid.clone());
    const qid created_qid = SEELE_TRY(cloned.fs()->create(cloned.token(), name, mode, perm));
    return OpenFile::make(std::move(cloned), created_qid, mode);
}

}  // namespace fs
