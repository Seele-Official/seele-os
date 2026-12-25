#include "fs/namespace.h"

#include <utility>

#include "fs/path.h"
#include "uapi/syscall.h"
#include "util/assert.h"

namespace fs {

namespace {

[[nodiscard]] bool is_strict_subpath(std::string_view parent, std::string_view candidate) noexcept {
    if(parent == "/") {
        return candidate.size() > 1 && candidate[0] == '/';
    }
    if(candidate.size() <= parent.size() + 1) {
        return false;
    }
    return candidate.starts_with(parent) && candidate[parent.size()] == '/';
}

inline void assert_abs_path(std::string_view path) noexcept {
    SEELE_ASSERT(!path.empty() && path[0] == '/', "Namespace: expected absolute path");
}

// Advance `(cur_fid, cur_qid)` through each non-empty, non-"." segment of
// `raw_path`, crossing any mounted replacement found at each intermediate and
// final component. When non-null, `last_hop` tracks strictly the final hop.
[[nodiscard]] Result<void> walk_segments(OwnedFid& cur_fid,
                                         qid& cur_qid,
                                         std::string_view raw_path,
                                         auto&& resolve_fn,
                                         auto* last_hop) noexcept {
    std::size_t i = 0;
    while(i < raw_path.size()) {
        while(i < raw_path.size() && raw_path[i] == '/') {
            ++i;
        }
        const std::size_t start = i;
        while(i < raw_path.size() && raw_path[i] != '/') {
            ++i;
        }
        if(i == start) {
            break;
        }
        const std::string_view seg{raw_path.data() + start, i - start};
        if(seg == ".") {
            continue;
        }
        if(!is_dir(cur_qid)) {
            return std::unexpected(uapi::err::NOTDIR);
        }
        cur_qid = SEELE_TRY(cur_fid.fs()->walk_one(cur_fid.id(), seg));
        if(last_hop != nullptr) {
            *last_hop = {};
        }
        if(RefPtr<Chan> mounted = resolve_fn(cur_fid.fs(), cur_qid.path, last_hop); mounted) {
            cur_fid = SEELE_TRY(mounted->clone_fid());
            cur_qid = mounted->qid_info();
        }
    }
    return {};
}

}  // namespace

Namespace::Namespace(RefPtr<Chan> root) noexcept : m_root(std::move(root)) {}

Namespace::~Namespace() noexcept {
    while(mount_head* head = m_heads.pop_front()) {
        while(mount_entry* entry = head->entries.pop_front()) {
            delete entry;
        }
        delete head;
    }
}

Result<RefPtr<Namespace>> Namespace::make(RefPtr<Filesystem> root_fs) noexcept {
    SEELE_ASSERT(root_fs, "Namespace::make() with null root_fs");
    const attach_result att = SEELE_TRY(root_fs->attach());
    OwnedFid root_fid{std::move(root_fs), att.fid};
    SEELE_ASSERT(is_dir(att.root_qid), "Namespace::make() root_fs root must be a dir");
    const PathBuf root_path{"/"};
    RefPtr<Chan> root_chan = Chan::make(std::move(root_fid), att.root_qid, root_path);
    return RefPtr<Namespace>::adopt(new Namespace(std::move(root_chan)));
}

RefPtr<Namespace> Namespace::clone() const noexcept {
    RefPtr<Chan> root_copy;
    IntrusiveList<mount_head, &mount_head::link> cloned_heads;

    {
        LockGuard guard{m_lock};
        root_copy = m_root;
        for(const mount_head& head: m_heads) {
            auto* new_head = new mount_head();
            new_head->mp_fs = head.mp_fs;
            new_head->mp_qid_path = head.mp_qid_path;
            cloned_heads.push_back(new_head);

            for(const mount_entry& entry: head.entries) {
                auto* new_entry = new mount_entry();
                new_entry->target_root = entry.target_root;
                new_entry->mount_path = entry.mount_path;
                new_entry->flags = entry.flags;
                new_head->entries.push_back(new_entry);
            }
        }
    }

    auto* copy = new Namespace(std::move(root_copy));
    while(mount_head* head = cloned_heads.pop_front()) {
        copy->m_heads.push_back(head);
    }
    return RefPtr<Namespace>::adopt(copy);
}

RefPtr<Chan> Namespace::root() const noexcept {
    LockGuard guard{m_lock};
    return m_root;
}

Namespace::mount_head* Namespace::find_head_locked(const Filesystem* fs,
                                                   uint64_t qid_path) noexcept {
    for(mount_head& head: m_heads) {
        if(head.mp_fs.get() == fs && head.mp_qid_path == qid_path) {
            return &head;
        }
    }
    return nullptr;
}

const Namespace::mount_head* Namespace::find_head_locked(const Filesystem* fs,
                                                         uint64_t qid_path) const noexcept {
    for(const mount_head& head: m_heads) {
        if(head.mp_fs.get() == fs && head.mp_qid_path == qid_path) {
            return &head;
        }
    }
    return nullptr;
}

RefPtr<Chan> Namespace::resolve_mount_locked(Filesystem* fs,
                                             uint64_t qid_path,
                                             std::string_view match_mount_path,
                                             mount_hop* out_last_hop) const noexcept {
    RefPtr<Chan> resolved{};
    mount_hop candidate_hop{};
    bool matched_hop = false;
    Filesystem* cur_fs = fs;
    uint64_t cur_qid = qid_path;
    for(std::size_t hop = 0; hop < MAX_MOUNT_HOPS; ++hop) {
        const mount_head* head = find_head_locked(cur_fs, cur_qid);
        if(head == nullptr || head->entries.empty()) {
            if(out_last_hop != nullptr && matched_hop) {
                *out_last_hop = std::move(candidate_hop);
            }
            return resolved;
        }
        const mount_entry* top = head->entries.front();
        if(out_last_hop != nullptr &&
           (match_mount_path.empty() || top->mount_path.view() == match_mount_path)) {
            candidate_hop.mp_fs = head->mp_fs;
            candidate_hop.mp_qid_path = head->mp_qid_path;
            matched_hop = true;
        }
        resolved = top->target_root;
        cur_fs = resolved->filesystem();
        cur_qid = resolved->qid_info().path;
    }
    SEELE_ASSERT(false, "Namespace mount table contains a cycle or exceeds MAX_MOUNT_HOPS");
}

RefPtr<Chan> Namespace::resolve_mount(Filesystem* fs,
                                      uint64_t qid_path,
                                      std::string_view match_mount_path,
                                      mount_hop* out_last_hop) const noexcept {
    LockGuard guard{m_lock};
    return resolve_mount_locked(fs, qid_path, match_mount_path, out_last_hop);
}

Result<Namespace::walk_state> Namespace::walk_internal(const Chan* base,
                                                       std::string_view path,
                                                       bool force_from_root,
                                                       bool record_last_hop) const noexcept {
    if(path.empty()) {
        return std::unexpected(uapi::err::INVAL);
    }

    const bool from_root =
        force_from_root || base == nullptr || path[0] == '/' || has_dotdot_component(path);

    const std::string_view base_abs = (base != nullptr) ? base->path() : std::string_view{"/"};
    const PathBuf norm = SEELE_TRY(normalize_path(base_abs, path));

    const std::string_view match_path = record_last_hop ? norm.view() : std::string_view{};
    auto resolve_fn = [this, match_path](Filesystem* fs, uint64_t qid_path, mount_hop* hop) {
        return resolve_mount(fs, qid_path, match_path, hop);
    };

    mount_hop last_hop{};
    mount_hop* const hop_ptr = record_last_hop ? &last_hop : nullptr;
    OwnedFid cur_fid{};
    qid cur_qid{};

    if(from_root) {
        RefPtr<Chan> start;
        {
            LockGuard guard{m_lock};
            SEELE_ASSERT(m_root != nullptr, "Namespace has null m_root");
            start = m_root;
            if(RefPtr<Chan> mounted = resolve_mount_locked(start->filesystem(),
                                                           start->qid_info().path,
                                                           match_path,
                                                           hop_ptr);
               mounted) {
                start = std::move(mounted);
            }
        }
        cur_fid = SEELE_TRY(start->clone_fid());
        cur_qid = start->qid_info();

        SEELE_TRY_VOID(walk_segments(cur_fid, cur_qid, norm.view(), resolve_fn, hop_ptr));
    } else {
        cur_fid = SEELE_TRY(base->clone_fid());
        cur_qid = base->qid_info();

        SEELE_TRY_VOID(walk_segments(cur_fid, cur_qid, path, resolve_fn, hop_ptr));
    }

    return walk_state{
        .fid = std::move(cur_fid),
        .id = cur_qid,
        .path = norm,
        .last_hop = std::move(last_hop),
    };
}

Result<RefPtr<Chan>> Namespace::walk(const Chan& base, std::string_view path) const noexcept {
    walk_state st = SEELE_TRY(walk_internal(&base, path, false, false));
    return Chan::make(std::move(st.fid), st.id, st.path);
}

Result<RefPtr<Chan>> Namespace::walk(std::string_view abs_path) const noexcept {
    assert_abs_path(abs_path);
    walk_state st = SEELE_TRY(walk_internal(nullptr, abs_path, false, false));
    return Chan::make(std::move(st.fid), st.id, st.path);
}

Result<void> Namespace::install_mount(RefPtr<Filesystem> mp_fs,
                                      uint64_t mp_qid_path,
                                      const PathBuf& mount_path,
                                      RefPtr<Chan> target_root,
                                      MountFlags flags) noexcept {
    mount_entry* old_entry = nullptr;
    bool rejected_cycle = false;

    {
        LockGuard guard{m_lock};

        Filesystem* const dst_fs = mp_fs.get();
        const uint64_t dst_qid = mp_qid_path;

        // Always reject self-loops, mount cycles, and chains exceeding MAX_MOUNT_HOPS.
        const Chan& target = *target_root;
        Filesystem* cur_fs = target.filesystem();
        uint64_t cur_qid = target.qid_info().path;

        if(cur_fs == dst_fs && cur_qid == dst_qid) {
            rejected_cycle = true;
        } else {
            for(std::size_t hop = 0; hop < MAX_MOUNT_HOPS; ++hop) {
                const mount_head* head = find_head_locked(cur_fs, cur_qid);
                if(head == nullptr || head->entries.empty()) {
                    break;
                }
                const RefPtr<Chan>& next = head->entries.front()->target_root;
                cur_fs = next->filesystem();
                cur_qid = next->qid_info().path;
                if(cur_fs == dst_fs && cur_qid == dst_qid) {
                    rejected_cycle = true;
                    break;
                }
                if(hop + 1 == MAX_MOUNT_HOPS) {
                    rejected_cycle = true;
                }
            }
        }

        if(!rejected_cycle) {
            auto* new_entry = new mount_entry();
            new_entry->target_root = std::move(target_root);
            new_entry->mount_path = mount_path;
            new_entry->flags = flags;

            if(mount_head* existing = find_head_locked(dst_fs, dst_qid); existing != nullptr) {
                old_entry = existing->entries.pop_front();
                existing->entries.push_front(new_entry);
            } else {
                auto* new_head = new mount_head();
                new_head->mp_fs = std::move(mp_fs);
                new_head->mp_qid_path = mp_qid_path;
                new_head->entries.push_front(new_entry);
                m_heads.push_back(new_head);
            }
        }
    }

    // Release `old_entry` outside `m_lock` so dropping its `RefPtr<Chan>` never
    // invokes `Filesystem::clunk()` under the namespace lock.
    delete old_entry;

    if(rejected_cycle) {
        return std::unexpected(uapi::err::INVAL);
    }
    return {};
}

Result<void> Namespace::mount_impl(const Chan* base,
                                   std::string_view target_path,
                                   RefPtr<Filesystem> fs,
                                   MountFlags flags) noexcept {
    SEELE_ASSERT(fs, "Namespace::mount() with null fs");
    if(flags != MountFlags::Replace) {
        return std::unexpected(uapi::err::NOTSUP);
    }

    const walk_state dst = SEELE_TRY(walk_internal(base, target_path, false, false));
    if(!is_dir(dst.id)) {
        return std::unexpected(uapi::err::NOTDIR);
    }

    const attach_result att = SEELE_TRY(fs->attach());
    OwnedFid target_fid{std::move(fs), att.fid};
    SEELE_ASSERT(is_dir(att.root_qid), "Namespace::mount() fs root must be a dir");

    RefPtr<Chan> target_root = Chan::make(std::move(target_fid), att.root_qid, dst.path);
    return install_mount(dst.fid.fs_ref(), dst.id.path, dst.path, std::move(target_root), flags);
}

Result<void> Namespace::mount(const Chan& base,
                              std::string_view target_path,
                              RefPtr<Filesystem> fs,
                              MountFlags flags) noexcept {
    return mount_impl(&base, target_path, std::move(fs), flags);
}

Result<void> Namespace::mount(std::string_view target_path,
                              RefPtr<Filesystem> fs,
                              MountFlags flags) noexcept {
    assert_abs_path(target_path);
    return mount_impl(nullptr, target_path, std::move(fs), flags);
}

Result<void> Namespace::bind_impl(const Chan* base,
                                  std::string_view src_path,
                                  std::string_view dst_path,
                                  MountFlags flags) noexcept {
    if(flags != MountFlags::Replace) {
        return std::unexpected(uapi::err::NOTSUP);
    }

    walk_state src = SEELE_TRY(walk_internal(base, src_path, false, false));
    const walk_state dst = SEELE_TRY(walk_internal(base, dst_path, false, false));

    if(is_dir(dst.id) != is_dir(src.id)) {
        return std::unexpected(is_dir(dst.id) ? uapi::err::NOTDIR : uapi::err::ISDIR);
    }

    RefPtr<Chan> target_root = Chan::make(std::move(src.fid), src.id, src.path);
    return install_mount(dst.fid.fs_ref(), dst.id.path, dst.path, std::move(target_root), flags);
}

Result<void> Namespace::bind(const Chan& base,
                             std::string_view src_path,
                             std::string_view dst_path,
                             MountFlags flags) noexcept {
    return bind_impl(&base, src_path, dst_path, flags);
}

Result<void> Namespace::bind(std::string_view src_path,
                             std::string_view dst_path,
                             MountFlags flags) noexcept {
    assert_abs_path(src_path);
    assert_abs_path(dst_path);
    return bind_impl(nullptr, src_path, dst_path, flags);
}

Result<void> Namespace::unmount_impl(const Chan* base, std::string_view target_path) noexcept {
    const walk_state resolved = SEELE_TRY(walk_internal(base, target_path, true, true));
    if(!resolved.last_hop.mp_fs) {
        return std::unexpected(uapi::err::INVAL);
    }

    mount_entry* detached_entry = nullptr;
    mount_head* detached_head = nullptr;
    int64_t err = 0;

    {
        LockGuard guard{m_lock};
        mount_head* head =
            find_head_locked(resolved.last_hop.mp_fs.get(), resolved.last_hop.mp_qid_path);
        if(head == nullptr || head->entries.empty()) {
            err = uapi::err::INVAL;
        } else {
            mount_entry* top = head->entries.front();
            const std::string_view mp_path = top->mount_path.view();
            const Filesystem* const top_target_fs = top->target_root->filesystem();

            for(const mount_head& other_head: m_heads) {
                if(other_head.mp_fs.get() != top_target_fs) {
                    continue;
                }
                for(const mount_entry& other_entry: other_head.entries) {
                    if(&other_entry == top) {
                        continue;
                    }
                    if(is_strict_subpath(mp_path, other_entry.mount_path.view())) {
                        err = uapi::err::BUSY;
                        break;
                    }
                }
                if(err != 0) {
                    break;
                }
            }

            if(err == 0) {
                detached_entry = head->entries.pop_front();
                if(head->entries.empty()) {
                    m_heads.erase(head);
                    detached_head = head;
                }
            }
        }
    }

    delete detached_entry;
    delete detached_head;

    if(err != 0) {
        return std::unexpected(err);
    }
    return {};
}

Result<void> Namespace::unmount(const Chan& base, std::string_view target_path) noexcept {
    return unmount_impl(&base, target_path);
}

Result<void> Namespace::unmount(std::string_view target_path) noexcept {
    assert_abs_path(target_path);
    return unmount_impl(nullptr, target_path);
}

Result<RefPtr<OpenFile>> Namespace::open_impl(const Chan* base,
                                              std::string_view path,
                                              OpenMode mode) const noexcept {
    if(!is_valid_open_mode(mode)) {
        return std::unexpected(uapi::err::INVAL);
    }
    walk_state st = SEELE_TRY(walk_internal(base, path, false, false));
    const qid opened_qid = SEELE_TRY(st.fid.fs()->open(st.fid.id(), mode));
    return OpenFile::make(std::move(st.fid), opened_qid, mode);
}

Result<RefPtr<OpenFile>> Namespace::open(const Chan& base,
                                         std::string_view path,
                                         OpenMode mode) const noexcept {
    return open_impl(&base, path, mode);
}

Result<RefPtr<OpenFile>> Namespace::open(std::string_view abs_path, OpenMode mode) const noexcept {
    assert_abs_path(abs_path);
    return open_impl(nullptr, abs_path, mode);
}

Result<RefPtr<OpenFile>> Namespace::create_impl(const Chan* base,
                                                std::string_view path,
                                                OpenMode mode,
                                                Mode perm) const noexcept {
    if(!is_valid_open_mode(mode)) {
        return std::unexpected(uapi::err::INVAL);
    }
    if(path.empty()) {
        return std::unexpected(uapi::err::INVAL);
    }

    // For relative dotdot-free paths with a base `Chan`, split directly so
    // forward creation continues to work inside detached subtrees.
    if(base != nullptr && path[0] != '/' && !has_dotdot_component(path)) {
        SEELE_TRY_VOID(normalize_path(base->path(), path));
        std::string_view trimmed = path;
        while(trimmed.size() > 1 && trimmed.back() == '/') {
            trimmed.remove_suffix(1);
        }
        const std::size_t slash = trimmed.rfind('/');
        if(slash == std::string_view::npos) {
            if(!is_valid_name(trimmed)) {
                return std::unexpected(uapi::err::INVAL);
            }
            return base->create(trimmed, mode, perm);
        }
        const std::string_view parent_rel{trimmed.data(), slash};
        const std::string_view name{trimmed.data() + slash + 1, trimmed.size() - slash - 1};
        if(!is_valid_name(name)) {
            return std::unexpected(uapi::err::INVAL);
        }
        walk_state parent = SEELE_TRY(walk_internal(base, parent_rel, false, false));
        if(!is_dir(parent.id)) {
            return std::unexpected(uapi::err::NOTDIR);
        }
        const qid created_qid =
            SEELE_TRY(parent.fid.fs()->create(parent.fid.id(), name, mode, perm));
        return OpenFile::make(std::move(parent.fid), created_qid, mode);
    }

    const std::string_view base_abs = (base != nullptr) ? base->path() : std::string_view{"/"};
    const PathBuf norm = SEELE_TRY(normalize_path(base_abs, path));
    const split_path parts = SEELE_TRY(split_parent_and_name(norm.view()));
    walk_state parent = SEELE_TRY(walk_internal(nullptr, parts.parent, false, false));
    if(!is_dir(parent.id)) {
        return std::unexpected(uapi::err::NOTDIR);
    }
    const qid created_qid =
        SEELE_TRY(parent.fid.fs()->create(parent.fid.id(), parts.name, mode, perm));
    return OpenFile::make(std::move(parent.fid), created_qid, mode);
}

Result<RefPtr<OpenFile>> Namespace::create(const Chan& base,
                                           std::string_view path,
                                           OpenMode mode,
                                           Mode perm) const noexcept {
    return create_impl(&base, path, mode, perm);
}

Result<RefPtr<OpenFile>> Namespace::create(std::string_view abs_path,
                                           OpenMode mode,
                                           Mode perm) const noexcept {
    assert_abs_path(abs_path);
    return create_impl(nullptr, abs_path, mode, perm);
}

Result<void> Namespace::mkdir(const Chan& base, std::string_view path, Mode perm) const noexcept {
    SEELE_TRY_VOID(create_impl(&base, path, OpenMode::Read, perm | Mode::Dir));
    return {};
}

Result<void> Namespace::mkdir(std::string_view abs_path, Mode perm) const noexcept {
    assert_abs_path(abs_path);
    SEELE_TRY_VOID(create_impl(nullptr, abs_path, OpenMode::Read, perm | Mode::Dir));
    return {};
}

Result<stat_info> Namespace::stat_impl(const Chan* base, std::string_view path) const noexcept {
    const walk_state st = SEELE_TRY(walk_internal(base, path, false, false));
    return st.fid.fs()->stat(st.fid.id());
}

Result<stat_info> Namespace::stat(const Chan& base, std::string_view path) const noexcept {
    return stat_impl(&base, path);
}

Result<stat_info> Namespace::stat(std::string_view abs_path) const noexcept {
    assert_abs_path(abs_path);
    return stat_impl(nullptr, abs_path);
}

Result<void> Namespace::wstat_impl(const Chan* base,
                                   std::string_view path,
                                   const stat_update& update) const noexcept {
    const walk_state st = SEELE_TRY(walk_internal(base, path, false, false));
    return st.fid.fs()->wstat(st.fid.id(), update);
}

Result<void> Namespace::wstat(const Chan& base,
                              std::string_view path,
                              const stat_update& update) const noexcept {
    return wstat_impl(&base, path, update);
}

Result<void> Namespace::wstat(std::string_view abs_path, const stat_update& update) const noexcept {
    assert_abs_path(abs_path);
    return wstat_impl(nullptr, abs_path, update);
}

Result<void> Namespace::remove_impl(const Chan* base, std::string_view path) const noexcept {
    const walk_state st = SEELE_TRY(walk_internal(base, path, false, false));
    return st.fid.fs()->remove(st.fid.id());
}

Result<void> Namespace::remove(const Chan& base, std::string_view path) const noexcept {
    return remove_impl(&base, path);
}

Result<void> Namespace::remove(std::string_view abs_path) const noexcept {
    assert_abs_path(abs_path);
    return remove_impl(nullptr, abs_path);
}

}  // namespace fs
