#include "fs/fatfs/fatfs.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <utility>

// `ff.h` defines `BYTE`/`WORD`/`DWORD`/`LBA_t`/`UINT` used by upstream `diskio.h`.
// clang-format off
#include "ff.h"
#include "diskio.h"
// clang-format on

#include "util/ascii.h"
#include "util/unique_ptr.h"

namespace fs {

using namespace uapi::err;

struct FatFs::VolumeState {
    FATFS fs{};
};

struct FatFs::FileState {
    FIL fil{};

    ~FileState() noexcept {
        if(this->fil.obj.fs != nullptr) {
            (void)f_close(&this->fil);
        }
    }
};

namespace {

using MkfsWorkBuf = std::array<std::byte, 1024>;
constexpr uint64_t MAX_FAT_SIZE = std::numeric_limits<FSIZE_t>::max();
constexpr uint64_t MAX_IO_CHUNK = std::numeric_limits<UINT>::max();

FsMutex g_volume_lock{};
std::array<std::atomic<io::BlockDevice*>, FF_VOLUMES> g_volume_slots{};

io::BlockDevice* dev_at(BYTE pdrv) noexcept {
    if(pdrv >= FF_VOLUMES) {
        return nullptr;
    }
    return g_volume_slots[pdrv].load(std::memory_order_acquire);
}

Result<uint8_t> claim_slot_locked(io::BlockDevice& dev) noexcept {
    if(dev.block_size() != FF_MAX_SS || dev.block_count() == 0 ||
       dev.block_count() > std::numeric_limits<LBA_t>::max()) {
        return std::unexpected(INVAL);
    }
    for(uint8_t slot = 0; slot < FF_VOLUMES; ++slot) {
        if(g_volume_slots[slot].load(std::memory_order_relaxed) == nullptr) {
            g_volume_slots[slot].store(&dev, std::memory_order_release);
            return slot;
        }
    }
    return std::unexpected(MFILE);
}

Result<void> check_fr(FRESULT fr) noexcept {
    static constexpr std::array<int64_t, 20> ERR_MAP = {
        0,    IO,    IO,    IO,    NOENT, NOENT, INVAL, ACCES, EXIST, BADF,
        ROFS, INVAL, NODEV, INVAL, INVAL, BUSY,  BUSY,  NOMEM, MFILE, INVAL,
    };
    static_assert(FR_INVALID_PARAMETER == ERR_MAP.size() - 1);
    if(fr == FR_OK) {
        return {};
    }
    const auto index = static_cast<std::size_t>(fr);
    return std::unexpected(index < ERR_MAP.size() ? ERR_MAP[index] : IO);
}

stat_info stat_from(PathView path,
                    const FILINFO& info,
                    bool fs_read_only,
                    FIL* open_fil = nullptr) noexcept {
    const bool is_dir = (info.fattrib & AM_DIR) != 0;
    const bool is_read_only = fs_read_only || (info.fattrib & AM_RDO) != 0;
    const Mode mode = is_dir ? (Mode::Dir | (is_read_only ? Mode{0555U} : Mode::DefaultDir))
                             : (is_read_only ? Mode{0444U} : Mode::DefaultFile);
    const uint64_t length = is_dir ? 0 : (open_fil != nullptr ? f_size(open_fil) : info.fsize);
    const uint64_t mtime = (static_cast<uint64_t>(info.fdate) << 16) | info.ftime;
    return stat_info{FatFs::make_qid(path, is_dir), mode, length, mtime, NameBuf{path.filename()}};
}

Result<void> resize_file(FIL* fp, uint64_t target, bool sync = true) noexcept {
    const uint64_t cur_size = f_size(fp);
    if(target != cur_size) {
        const auto seek_pos = static_cast<FSIZE_t>(std::min(cur_size, target));
        SEELE_TRY_VOID(check_fr(f_lseek(fp, seek_pos)));
    }
    if(target < cur_size) {
        SEELE_TRY_VOID(check_fr(f_truncate(fp)));
    } else if(target > cur_size) {
        std::array<std::byte, 512> zero_buf{};
        uint64_t remaining = target - cur_size;
        while(remaining > 0) {
            UINT bytes_written = 0;
            const auto chunk = static_cast<UINT>(std::min<uint64_t>(remaining, zero_buf.size()));
            SEELE_TRY_VOID(check_fr(f_write(fp, zero_buf.data(), chunk, &bytes_written)));
            if(bytes_written < chunk) {
                return std::unexpected(NOSPC);
            }
            remaining -= bytes_written;
        }
    }
    if(sync) {
        return check_fr(f_sync(fp));
    }
    return {};
}

DRESULT disk_io(BYTE pdrv, void* buf, LBA_t sector, UINT count, bool is_write) noexcept {
    io::BlockDevice* const dev = dev_at(pdrv);
    if(dev == nullptr || buf == nullptr) {
        if(buf == nullptr || pdrv >= FF_VOLUMES) {
            return RES_PARERR;
        }
        return RES_NOTRDY;
    }
    if(is_write && dev->is_read_only()) {
        return RES_WRPRT;
    }
    if(count == 0) {
        return RES_OK;
    }
    const std::size_t byte_count = static_cast<std::size_t>(count) * dev->block_size();
    Result<void> result{};
    if(is_write) {
        result = dev->write_blocks(sector, {static_cast<const std::byte*>(buf), byte_count});
    } else {
        result = dev->read_blocks(sector, {static_cast<std::byte*>(buf), byte_count});
    }
    if(result) {
        return RES_OK;
    }
    if(result.error() == ROFS) {
        return RES_WRPRT;
    }
    if(result.error() == INVAL) {
        return RES_PARERR;
    }
    return RES_ERROR;
}

}  // namespace

Result<FatFs::FileState*> FatFs::open_fil(const char* path, uint8_t flags) noexcept {
    UniquePtr<FileState> state{new FileState{}};
    SEELE_TRY_VOID(check_fr(f_open(&state->fil, path, flags)));
    return state.release();
}

FixedString<PATH_MAX + 2> FatFs::fpath(uint8_t pdrv, std::string_view suffix) noexcept {
    FixedString<PATH_MAX + 2> out{};
    (void)out.push_back(ascii::to_digit(pdrv));
    (void)out.push_back(':');
    SEELE_ASSERT(out.append(suffix), "FatFs: path exceeds FatPathBuf");
    return out;
}

Result<BasicPath<PATH_MAX>> FatFs::join_name(PathView base, std::string_view name) noexcept {
    SEELE_TRY_VOID(require(name.find('\\') == std::string_view::npos, INVAL));
    return BasicPath<PATH_MAX>{base.view()}
        .join_child(name, NAME_MAX)
        .transform_error(to_vfs_error);
}

FatFs::FatFid& FatFs::resolve_fid_locked(FidToken token) noexcept {
    auto* entry = token.as<FatFid*>();
    SEELE_ASSERT(entry != nullptr && entry->owner == this && entry->link.is_linked(),
                 "FatFs: invalid fid");
    return *entry;
}

bool FatFs::has_other_open_locked(const FatFid* exclude,
                                  PathView target_path,
                                  bool include_subtree,
                                  bool writable_only) const noexcept {
    for(const FatFid& other: m_fids) {
        if(&other == exclude || !other.is_open) {
            continue;
        }
        if(writable_only && !is_writable_mode(other.open_mode)) {
            continue;
        }
        const bool matches = include_subtree ? other.path.is_subpath_of(target_path, true)
                                             : other.path.equals(target_path, true);
        if(matches) {
            return true;
        }
    }
    return false;
}

void FatFs::rename_fids_locked(PathView old_path, const BasicPath<PATH_MAX>& new_path) noexcept {
    for(FatFid& other: m_fids) {
        if(!other.path.is_subpath_of(old_path, true)) {
            continue;
        }
        const auto rel = *other.path.lexically_relative(old_path, true);
        BasicPath<PATH_MAX> updated = new_path;
        if(rel == "." || updated.append(rel)) {
            other.path = updated;
            other.id = make_qid(other.path, other.is_dir);
        }
    }
}

FatFs::~FatFs() noexcept {
    static_assert(sizeof(FatFs) <= FatFs::MAX_ALLOC_SIZE, "FatFs exceeds FatFs::MAX_ALLOC_SIZE");
    static_assert(sizeof(FatFid) <= FatFs::MAX_ALLOC_SIZE, "FatFid exceeds FatFs::MAX_ALLOC_SIZE");
    static_assert(sizeof(VolumeState) <= FatFs::MAX_ALLOC_SIZE,
                  "VolumeState exceeds FatFs::MAX_ALLOC_SIZE");
    static_assert(sizeof(FileState) <= FatFs::MAX_ALLOC_SIZE,
                  "FileState exceeds FatFs::MAX_ALLOC_SIZE");
    static_assert(sizeof(MkfsWorkBuf) <= FatFs::MAX_ALLOC_SIZE,
                  "MkfsWorkBuf exceeds FatFs::MAX_ALLOC_SIZE");
    SEELE_ASSERT(m_fids.empty(), "FatFs destroyed with active fids");
    LockGuard guard{g_volume_lock};
    (void)f_mount(nullptr, fpath(m_pdrv).c_str(), 0);
    g_volume_slots[m_pdrv].store(nullptr, std::memory_order_release);
    delete m_vol;
}

Result<void> FatFs::format(io::BlockDevice& dev, const fat_format_opts& opts) noexcept {
    static constexpr std::array<BYTE, 3> FMTS = {FM_ANY, FM_FAT, FM_FAT32};
    SEELE_TRY_VOID(require(!dev.is_read_only(), ROFS));
    const auto type_index = static_cast<std::size_t>(opts.type);
    SEELE_TRY_VOID(require(type_index < FMTS.size() && opts.label.size() <= 11, INVAL));
    const MKFS_PARM parm{static_cast<BYTE>(FM_SFD | FMTS[type_index]), 2, 1, 0, opts.cluster_size};
    UniquePtr<MkfsWorkBuf> work{new MkfsWorkBuf{}};

    LockGuard guard{g_volume_lock};
    const uint8_t pdrv = SEELE_TRY(claim_slot_locked(dev));
    const auto drv = fpath(pdrv);
    FRESULT fr = f_mkfs(drv.c_str(), &parm, work->data(), static_cast<UINT>(work->size()));
    if(fr == FR_OK && !opts.label.empty()) {
        UniquePtr<VolumeState> tmp_vol{new VolumeState{}};
        fr = f_mount(&tmp_vol->fs, drv.c_str(), 1);
        if(fr == FR_OK) {
            fr = f_setlabel(fpath(pdrv, opts.label).c_str());
            (void)f_mount(nullptr, drv.c_str(), 0);
        }
    }
    g_volume_slots[pdrv].store(nullptr, std::memory_order_release);
    SEELE_TRY_VOID(check_fr(fr));
    return dev.flush();
}

Result<RefPtr<FatFs>> FatFs::mount(io::BlockDevice& dev) noexcept {
    UniquePtr<VolumeState> vol{new VolumeState{}};
    LockGuard guard{g_volume_lock};
    const uint8_t pdrv = SEELE_TRY(claim_slot_locked(dev));
    const auto drv = fpath(pdrv);
    const FRESULT fr = f_mount(&vol->fs, drv.c_str(), 1);
    if(fr != FR_OK) {
        (void)f_mount(nullptr, drv.c_str(), 0);
        g_volume_slots[pdrv].store(nullptr, std::memory_order_release);
        return std::unexpected(check_fr(fr).error());
    }
    return RefPtr<FatFs>::adopt(new FatFs(dev, pdrv, vol.release()));
}

Result<attach_result> FatFs::attach() noexcept {
    LockGuard guard{m_lock};
    const qid root_id = make_qid("/", true);
    auto* fid = new FatFid{
        .owner = this,
        .path = BasicPath<PATH_MAX>{"/"},
        .id = root_id,
        .is_dir = true,
    };
    m_fids.push_back(fid);
    return attach_result{FidToken::from(fid), root_id};
}

Result<FidToken> FatFs::clone(FidToken token) noexcept {
    LockGuard guard{m_lock};
    const FatFid& src = resolve_fid_locked(token);
    SEELE_ASSERT(!src.is_open, "FatFs::clone() on opened fid");
    auto* copy = new FatFid{
        .owner = this,
        .path = src.path,
        .id = src.id,
        .is_dir = src.is_dir,
    };
    m_fids.push_back(copy);
    return FidToken::from(copy);
}

Result<qid> FatFs::walk_one(FidToken token, std::string_view name) noexcept {
    SEELE_ASSERT(is_valid_name(name), "FatFs::walk_one() invalid name");
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    SEELE_ASSERT(!fid.is_open, "FatFs::walk_one() on opened fid");
    SEELE_TRY_VOID(require(fid.is_dir, NOTDIR));

    const auto probe = SEELE_TRY(join_name(fid.path, name));
    FILINFO info{};
    SEELE_TRY_VOID(check_fr(f_stat(fpath(m_pdrv, probe).c_str(), &info)));

    const std::string_view disk_name{info.fname};
    const std::string_view entry_name =
        (!disk_name.empty() && disk_name.size() <= NAME_MAX) ? disk_name : name;
    fid.path = SEELE_TRY(join_name(fid.path, entry_name));
    fid.is_dir = (info.fattrib & AM_DIR) != 0;
    fid.id = make_qid(fid.path, fid.is_dir);
    return fid.id;
}

Result<qid> FatFs::open(FidToken token, OpenMode mode) noexcept {
    SEELE_ASSERT(is_valid_open_mode(mode), "FatFs::open() invalid OpenMode");
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    SEELE_ASSERT(!fid.is_open, "FatFs::open() on opened fid");

    const auto full_path = fpath(m_pdrv, fid.path);
    const bool writable = is_writable_mode(mode);
    if(fid.is_dir) {
        SEELE_TRY_VOID(require(!writable && !has_flag(mode, OpenMode::Append), ISDIR));
        DIR dir{};
        SEELE_TRY_VOID(check_fr(f_opendir(&dir, full_path.c_str())));
        (void)f_closedir(&dir);
    } else {
        SEELE_TRY_VOID(require(!writable || !m_dev->is_read_only(), ROFS));
        SEELE_TRY_VOID(require(!has_other_open_locked(&fid, fid.path, false, !writable), BUSY));
        const BYTE flags =
            FA_OPEN_EXISTING | (can_read(mode) ? FA_READ : 0) | (writable ? FA_WRITE : 0);
        UniquePtr<FileState> state{SEELE_TRY(open_fil(full_path.c_str(), flags))};
        if(has_flag(mode, OpenMode::Trunc)) {
            SEELE_TRY_VOID(resize_file(&state->fil, 0));
        }
        fid.fil = state.release();
    }
    fid.is_open = true;
    fid.open_mode = mode;
    return fid.id;
}

Result<qid>
    FatFs::create(FidToken dir_token, std::string_view name, OpenMode mode, Mode perm) noexcept {
    SEELE_ASSERT(is_valid_open_mode(mode) && is_valid_name(name), "FatFs::create() invalid args");
    const bool make_dir = fs::is_dir(perm);
    const bool writable = is_writable_mode(mode);
    SEELE_TRY_VOID(require(!make_dir || (!writable && !has_flag(mode, OpenMode::Append)), ISDIR));

    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(dir_token);
    SEELE_ASSERT(!fid.is_open, "FatFs::create() on opened fid");
    SEELE_TRY_VOID(require(fid.is_dir, NOTDIR));
    SEELE_TRY_VOID(require(!m_dev->is_read_only(), ROFS));

    const auto child = SEELE_TRY(join_name(fid.path, name));
    const auto full_path = fpath(m_pdrv, child);
    if(make_dir) {
        SEELE_TRY_VOID(check_fr(f_mkdir(full_path.c_str())));
        if((static_cast<uint32_t>(perm) & 0222U) == 0U) {
            (void)f_chmod(full_path.c_str(), AM_RDO, AM_RDO);
        }
    } else {
        SEELE_TRY_VOID(require(!has_other_open_locked(&fid, child, false, !writable), BUSY));
        const BYTE flags = FA_CREATE_NEW | FA_WRITE | (can_read(mode) ? FA_READ : 0);
        UniquePtr<FileState> state{SEELE_TRY(open_fil(full_path.c_str(), flags))};
        const auto sync_res = check_fr(f_sync(&state->fil));
        if(!sync_res) {
            state.reset();
            (void)f_unlink(full_path.c_str());
            return std::unexpected(sync_res.error());
        }
        fid.fil = state.release();
    }
    fid.path = child;
    fid.is_dir = make_dir;
    fid.is_open = true;
    fid.open_mode = mode;
    fid.id = make_qid(child, make_dir);
    return fid.id;
}

Result<std::size_t> FatFs::read(FidToken token,
                                uint64_t offset,
                                std::span<std::byte> out) noexcept {
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    SEELE_ASSERT(fid.is_open && can_read(fid.open_mode), "FatFs::read() invalid open state");
    SEELE_TRY_VOID(require(!fid.is_dir, ISDIR));

    FIL* const fp = &fid.fil->fil;
    const uint64_t file_size = f_size(fp);
    if(out.empty() || offset >= file_size) {
        return 0;
    }
    SEELE_TRY_VOID(check_fr(f_lseek(fp, static_cast<FSIZE_t>(offset))));
    const uint64_t to_read = std::min<uint64_t>(out.size(), file_size - offset);
    uint64_t total_read = 0;
    while(total_read < to_read) {
        const auto chunk =
            static_cast<UINT>(std::min<uint64_t>(to_read - total_read, MAX_IO_CHUNK));
        UINT bytes_read = 0;
        SEELE_TRY_VOID(check_fr(f_read(fp, out.data() + total_read, chunk, &bytes_read)));
        total_read += bytes_read;
        if(bytes_read < chunk) {
            break;
        }
    }
    return static_cast<std::size_t>(total_read);
}

Result<std::size_t> FatFs::write(FidToken token,
                                 uint64_t offset,
                                 std::span<const std::byte> data) noexcept {
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    SEELE_ASSERT(fid.is_open && can_write(fid.open_mode), "FatFs::write() invalid open state");
    SEELE_TRY_VOID(require(!fid.is_dir, ISDIR));
    SEELE_TRY_VOID(require(!m_dev->is_read_only(), ROFS));
    if(data.empty()) {
        return 0;
    }

    FIL* const fp = &fid.fil->fil;
    const uint64_t cur_size = f_size(fp);
    const uint64_t write_offset = has_flag(fid.open_mode, OpenMode::Append) ? cur_size : offset;
    SEELE_TRY_VOID(
        require(write_offset <= MAX_FAT_SIZE && data.size() <= MAX_FAT_SIZE - write_offset, NOSPC));
    if(write_offset > cur_size) {
        SEELE_TRY_VOID(resize_file(fp, write_offset, false));
    } else {
        SEELE_TRY_VOID(check_fr(f_lseek(fp, static_cast<FSIZE_t>(write_offset))));
    }

    uint64_t total_written = 0;
    while(total_written < data.size()) {
        const auto chunk =
            static_cast<UINT>(std::min<uint64_t>(data.size() - total_written, MAX_IO_CHUNK));
        UINT bytes_written = 0;
        SEELE_TRY_VOID(check_fr(f_write(fp, data.data() + total_written, chunk, &bytes_written)));
        total_written += bytes_written;
        if(bytes_written < chunk) {
            break;
        }
    }
    SEELE_TRY_VOID(check_fr(f_sync(fp)));
    SEELE_TRY_VOID(require(total_written == data.size(), NOSPC));
    return static_cast<std::size_t>(total_written);
}

Result<std::size_t> FatFs::read_dir(FidToken token,
                                    uint64_t offset,
                                    std::span<dir_entry> out) noexcept {
    LockGuard guard{m_lock};
    const FatFid& fid = resolve_fid_locked(token);
    SEELE_ASSERT(fid.is_open && can_read(fid.open_mode), "FatFs::read_dir() invalid open state");
    SEELE_TRY_VOID(require(fid.is_dir, NOTDIR));

    DIR dir{};
    SEELE_TRY_VOID(check_fr(f_opendir(&dir, fpath(m_pdrv, fid.path).c_str())));
    uint64_t entry_index = 0;
    std::size_t count = 0;
    FRESULT fr = FR_OK;
    while(count < out.size()) {
        FILINFO info{};
        fr = f_readdir(&dir, &info);
        if(fr != FR_OK || info.fname[0] == '\0') {
            break;
        }
        const std::string_view entry_name{info.fname};
        if(entry_name == "." || entry_name == ".." || entry_name.size() > NAME_MAX) {
            continue;
        }
        if(entry_index++ < offset) {
            continue;
        }
        if(const auto child = fid.path.join_child(entry_name, NAME_MAX)) {
            out[count++] = stat_from(*child, info, m_dev->is_read_only());
        }
    }
    (void)f_closedir(&dir);
    SEELE_TRY_VOID(check_fr(fr));
    return count;
}

Result<stat_info> FatFs::stat(FidToken token) noexcept {
    LockGuard guard{m_lock};
    const FatFid& fid = resolve_fid_locked(token);
    if(fid.path == "/") {
        const Mode root_mode = Mode::Dir | (m_dev->is_read_only() ? Mode{0555U} : Mode::DefaultDir);
        return stat_info{make_qid("/", true), root_mode, 0, 0, NameBuf{"/"}};
    }
    FILINFO info{};
    SEELE_TRY_VOID(check_fr(f_stat(fpath(m_pdrv, fid.path).c_str(), &info)));
    FIL* const open_fil = fid.fil != nullptr ? &fid.fil->fil : nullptr;
    return stat_from(fid.path, info, m_dev->is_read_only(), open_fil);
}

Result<void> FatFs::wstat(FidToken token, const stat_update& update) noexcept {
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    SEELE_TRY_VOID(require(!m_dev->is_read_only(), ROFS));

    BasicPath<PATH_MAX> next_path{};
    if(update.name) {
        SEELE_TRY_VOID(require(fid.path != "/" && is_valid_name(update.name->view()), INVAL));
        const auto target_path = SEELE_TRY(join_name(fid.path.parent_path(), update.name->view()));
        if(target_path != fid.path) {
            SEELE_TRY_VOID(
                require(!fid.is_open && !has_other_open_locked(&fid, fid.path, true), BUSY));
            SEELE_TRY_VOID(require(!target_path.equals(fid.path, true), EXIST));
            FILINFO info{};
            const FRESULT fr = f_stat(fpath(m_pdrv, target_path).c_str(), &info);
            SEELE_TRY_VOID(require(fr != FR_OK, EXIST));
            if(fr != FR_NO_FILE && fr != FR_NO_PATH) {
                return check_fr(fr);
            }
            next_path = target_path;
        }
    }

    SEELE_TRY_VOID(require(!update.mode || fs::is_dir(*update.mode) == fid.is_dir, INVAL));
    if(update.length) {
        SEELE_TRY_VOID(require(!fid.is_dir, ISDIR));
        SEELE_TRY_VOID(require(*update.length <= MAX_FAT_SIZE, NOSPC));
        SEELE_TRY_VOID(require(!has_other_open_locked(&fid, fid.path, false), BUSY));
        SEELE_TRY_VOID(require(!fid.is_open || can_write(fid.open_mode), BADF));
        UniquePtr<FileState> tmp_fil{};
        if(fid.fil == nullptr) {
            const BYTE flags = FA_OPEN_EXISTING | FA_READ | FA_WRITE;
            tmp_fil.reset(SEELE_TRY(open_fil(fpath(m_pdrv, fid.path).c_str(), flags)));
        }
        FIL* const fp = fid.fil != nullptr ? &fid.fil->fil : &tmp_fil->fil;
        SEELE_TRY_VOID(resize_file(fp, *update.length));
    }

    if(!next_path.empty()) {
        const BasicPath<PATH_MAX> old_path = fid.path;
        const auto old_fp = fpath(m_pdrv, old_path);
        const auto new_fp = fpath(m_pdrv, next_path);
        SEELE_TRY_VOID(check_fr(f_rename(old_fp.c_str(), new_fp.c_str())));
        rename_fids_locked(old_path, next_path);
    }

    if((update.mode || update.mtime) && fid.path != "/") {
        const auto full_path = fpath(m_pdrv, fid.path);
        if(update.mode) {
            if(fid.fil != nullptr) {
                (void)f_sync(&fid.fil->fil);
            }
            const BYTE attr = (static_cast<uint32_t>(*update.mode) & 0222U) != 0U ? 0 : AM_RDO;
            SEELE_TRY_VOID(check_fr(f_chmod(full_path.c_str(), attr, AM_RDO)));
        }
        if(update.mtime && (*update.mtime >> 16) != 0) {
            FILINFO ts{};
            ts.fdate = static_cast<WORD>(*update.mtime >> 16);
            ts.ftime = static_cast<WORD>(*update.mtime);
            (void)f_utime(full_path.c_str(), &ts);
        }
    }
    return {};
}

Result<void> FatFs::remove(FidToken token) noexcept {
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    SEELE_TRY_VOID(require(!m_dev->is_read_only(), ROFS));
    SEELE_TRY_VOID(require(fid.path != "/" && !has_other_open_locked(&fid, fid.path, true), BUSY));

    const auto full_path = fpath(m_pdrv, fid.path);
    if(fid.is_dir) {
        DIR dir{};
        SEELE_TRY_VOID(check_fr(f_opendir(&dir, full_path.c_str())));
        FRESULT fr = FR_OK;
        bool is_empty = true;
        while(is_empty) {
            FILINFO info{};
            fr = f_readdir(&dir, &info);
            if(fr != FR_OK || info.fname[0] == '\0') {
                break;
            }
            const std::string_view entry_name{info.fname};
            if(entry_name != "." && entry_name != "..") {
                is_empty = false;
            }
        }
        (void)f_closedir(&dir);
        SEELE_TRY_VOID(check_fr(fr));
        if(!is_empty) {
            return std::unexpected(NOTEMPTY);
        }
    }

    delete std::exchange(fid.fil, nullptr);
    fid.is_open = false;
    return check_fr(f_unlink(full_path.c_str()));
}

void FatFs::clunk(FidToken token) noexcept {
    LockGuard guard{m_lock};
    FatFid& fid = resolve_fid_locked(token);
    delete std::exchange(fid.fil, nullptr);
    m_fids.erase(&fid);
    delete &fid;
}

}  // namespace fs

extern "C" {

    DSTATUS disk_status(BYTE pdrv) {
        io::BlockDevice* const dev = fs::dev_at(pdrv);
        if(dev == nullptr || dev->block_size() != FF_MAX_SS) {
            return STA_NOINIT | STA_NODISK;
        }
        return dev->is_read_only() ? STA_PROTECT : 0;
    }

    DSTATUS disk_initialize(BYTE pdrv) {
        return disk_status(pdrv);
    }

    DRESULT disk_read(BYTE pdrv, BYTE* buf, LBA_t sector, UINT count) {
        return fs::disk_io(pdrv, buf, sector, count, false);
    }

    DRESULT disk_write(BYTE pdrv, const BYTE* buf, LBA_t sector, UINT count) {
        return fs::disk_io(pdrv, const_cast<BYTE*>(buf), sector, count, true);
    }

    DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void* buf) {
        io::BlockDevice* const dev = fs::dev_at(pdrv);
        if(dev == nullptr || (cmd != CTRL_SYNC && buf == nullptr)) {
            if(dev == nullptr && pdrv < FF_VOLUMES) {
                return RES_NOTRDY;
            }
            return RES_PARERR;
        }
        switch(cmd) {
            case CTRL_SYNC: {
                return dev->flush() ? RES_OK : RES_ERROR;
            }
            case GET_SECTOR_COUNT: {
                if(dev->block_count() > std::numeric_limits<LBA_t>::max()) {
                    return RES_PARERR;
                }
                *static_cast<LBA_t*>(buf) = static_cast<LBA_t>(dev->block_count());
                return RES_OK;
            }
            case GET_SECTOR_SIZE: {
                *static_cast<WORD*>(buf) = static_cast<WORD>(dev->block_size());
                return RES_OK;
            }
            case GET_BLOCK_SIZE: {
                *static_cast<DWORD*>(buf) = 1;
                return RES_OK;
            }
            default: {
                return RES_PARERR;
            }
        }
    }

}  // extern "C"
