#include "fs/memfs.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "uapi/syscall.h"
#include "util/assert.h"

namespace fs {

namespace {

// Return an iterator to the `index`-th chunk in `chunks` (or `chunks.end()`).
template <typename List>
[[nodiscard]] auto chunk_at(List& chunks, std::size_t index) noexcept {
    auto it = chunks.begin();
    for(std::size_t i = 0; i < index && it != chunks.end(); ++i) {
        ++it;
    }
    return it;
}

}  // namespace

MemFs::MemNode::~MemNode() noexcept {
    MemFs::free_chunks(*this);
}

MemFs::MemFs(MemNode* root) noexcept : m_root(root) {}

MemFs::~MemFs() noexcept {
    SEELE_ASSERT(m_fids.empty(), "MemFs destroyed with active fids");
    SEELE_ASSERT(m_root != nullptr, "MemFs has null root");
    destroy_subtree(m_root);
    SEELE_ASSERT(m_root->fid_count == 0, "MemFs root still has active fids");
    delete m_root;
    m_root = nullptr;
}

void MemFs::destroy_subtree(MemNode* root) noexcept {
    MemNode* cur = root;
    while(cur != nullptr) {
        if(MemNode* child = cur->children.pop_front(); child != nullptr) {
            child->parent = cur;
            child->unlinked = true;
            cur = child;
        } else {
            MemNode* parent = cur->parent;
            cur->parent = nullptr;
            if(cur != root) {
                SEELE_ASSERT(cur->fid_count == 0, "MemFs child still has active fids");
                delete cur;
            }
            cur = parent;
        }
    }
}

void MemFs::free_chunks(MemNode& node) noexcept {
    while(mem_chunk* chunk = node.chunks.pop_front()) {
        delete chunk;
    }
}

void MemFs::fill_stat(const MemNode& node, stat_info& out) noexcept {
    out.id = node.id;
    out.mode = node.mode;
    out.length = node.length;
    out.mtime = node.mtime;
    out.name = node.name;
}

MemFs::mem_fid* MemFs::find_fid_locked(FidId fid) noexcept {
    if(fid == INVALID_FID) {
        return nullptr;
    }
    return m_fids.find(fid);
}

MemFs::mem_fid* MemFs::alloc_fid_locked(MemNode* node) noexcept {
    auto* fid = new mem_fid();
    SEELE_ASSERT(m_next_fid != INVALID_FID, "MemFs::m_next_fid overflow");
    fid->id = m_next_fid++;
    fid->node = node;
    ++node->fid_count;
    SEELE_ASSERT(m_fids.insert(fid), "MemFs::alloc_fid_locked() duplicate fid");
    return fid;
}

MemFs::MemNode* MemFs::release_fid_node_locked(MemNode* node) noexcept {
    SEELE_ASSERT(node != nullptr && node->fid_count > 0, "MemFs::fid_count underflow");
    --node->fid_count;
    if(node->unlinked && node->fid_count == 0) {
        return node;
    }
    return nullptr;
}

MemFs::MemNode* MemFs::find_child_locked(MemNode& dir, std::string_view name) noexcept {
    return dir.children.find(name);
}

void MemFs::resize_chunks_locked(MemNode& node, uint64_t new_length) noexcept {
    SEELE_ASSERT(new_length <= MAX_FILE_SIZE,
                 "MemFs::resize_chunks_locked() exceeds MAX_FILE_SIZE");
    constexpr uint64_t CS = mem_chunk::DATA_SIZE;
    const uint64_t needed_chunks = (new_length == 0) ? 0 : ((new_length - 1) / CS + 1);
    const std::size_t current_chunks = node.chunks.size();

    if(needed_chunks > current_chunks) {
        const std::size_t to_add = static_cast<std::size_t>(needed_chunks - current_chunks);
        for(std::size_t i = 0; i < to_add; ++i) {
            node.chunks.push_back(new mem_chunk());
        }
    } else if(needed_chunks < current_chunks) {
        const std::size_t to_remove = current_chunks - static_cast<std::size_t>(needed_chunks);
        for(std::size_t i = 0; i < to_remove; ++i) {
            mem_chunk* chunk = node.chunks.pop_back();
            delete chunk;
        }
    }
    // Zero any tail bytes past `new_length` in the last chunk when shrinking
    // (including within the same chunk) so future growth never exposes stale data.
    if(new_length < node.length && !node.chunks.empty()) {
        const std::size_t tail = static_cast<std::size_t>(new_length % CS);
        if(tail != 0) {
            mem_chunk* last = node.chunks.back();
            std::fill(last->data.begin() + static_cast<std::ptrdiff_t>(tail),
                      last->data.end(),
                      std::byte{0});
        }
    }
    node.length = new_length;
}

RefPtr<MemFs> MemFs::make() noexcept {
    auto* root = new MemNode();
    root->id = qid{.path = 1, .version = 0, .type = QidType::Dir};
    root->mode = Mode::Dir | Mode::DefaultDir;
    root->name = NameBuf{"/"};
    return RefPtr<MemFs>::adopt(new MemFs(root));
}

Result<attach_result> MemFs::attach() noexcept {
    LockGuard guard{m_lock};
    mem_fid* fid = alloc_fid_locked(m_root);
    return attach_result{.fid = fid->id, .root_qid = m_root->id};
}

Result<FidId> MemFs::clone(FidId fid) noexcept {
    LockGuard guard{m_lock};
    mem_fid* src = find_fid_locked(fid);
    SEELE_ASSERT(src != nullptr, "MemFs::clone() unknown fid");
    SEELE_ASSERT(!src->is_open, "MemFs::clone() on opened fid");
    mem_fid* copy = alloc_fid_locked(src->node);
    return copy->id;
}

Result<qid> MemFs::walk_one(FidId fid, std::string_view name) noexcept {
    SEELE_ASSERT(is_valid_name(name), "MemFs::walk_one() invalid name");

    MemNode* dead_node = nullptr;
    qid result_qid{};
    {
        LockGuard guard{m_lock};
        mem_fid* entry = find_fid_locked(fid);
        SEELE_ASSERT(entry != nullptr, "MemFs::walk_one() unknown fid");
        SEELE_ASSERT(!entry->is_open, "MemFs::walk_one() on opened fid");
        if(!fs::is_dir(entry->node->id)) {
            return std::unexpected(uapi::err::NOTDIR);
        }
        MemNode* child = find_child_locked(*entry->node, name);
        if(child == nullptr) {
            return std::unexpected(uapi::err::NOENT);
        }
        dead_node = release_fid_node_locked(entry->node);
        entry->node = child;
        ++child->fid_count;
        result_qid = child->id;
    }
    delete dead_node;
    return result_qid;
}

Result<qid> MemFs::open(FidId fid, OpenMode mode) noexcept {
    SEELE_ASSERT(is_valid_open_mode(mode), "MemFs::open() invalid OpenMode");
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr, "MemFs::open() unknown fid");
    SEELE_ASSERT(!entry->is_open, "MemFs::open() on already-opened fid");
    MemNode& node = *entry->node;
    if(fs::is_dir(node.id)) {
        if(can_write(mode) || has_flag(mode, OpenMode::Trunc) || has_flag(mode, OpenMode::Append)) {
            return std::unexpected(uapi::err::ISDIR);
        }
    } else if(has_flag(mode, OpenMode::Trunc)) {
        free_chunks(node);
        node.length = 0;
        ++node.id.version;
    }
    entry->is_open = true;
    entry->open_mode = mode;
    return node.id;
}

Result<qid> MemFs::create(FidId dir_fid, std::string_view name, OpenMode mode, Mode perm) noexcept {
    SEELE_ASSERT(is_valid_open_mode(mode), "MemFs::create() invalid OpenMode");
    SEELE_ASSERT(is_valid_name(name), "MemFs::create() invalid name");
    const bool make_dir = fs::is_dir(perm);
    if(make_dir &&
       (can_write(mode) || has_flag(mode, OpenMode::Trunc) || has_flag(mode, OpenMode::Append))) {
        return std::unexpected(uapi::err::ISDIR);
    }

    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(dir_fid);
    SEELE_ASSERT(entry != nullptr, "MemFs::create() unknown fid");
    SEELE_ASSERT(!entry->is_open, "MemFs::create() on opened fid");
    MemNode& dir = *entry->node;
    if(!fs::is_dir(dir.id)) {
        return std::unexpected(uapi::err::NOTDIR);
    }
    if(dir.unlinked) {
        return std::unexpected(uapi::err::NOENT);
    }
    if(find_child_locked(dir, name) != nullptr) {
        return std::unexpected(uapi::err::EXIST);
    }

    auto* node = new MemNode();
    node->id = qid{
        .path = m_next_qid_path++,
        .version = 0,
        .type = make_dir ? QidType::Dir : QidType::File,
    };
    node->mode = (make_dir ? Mode::Dir : Mode::None) | perm_bits(perm);
    node->name = NameBuf{name};
    node->parent = &dir;

    // Parent directory owns the node in `children`; fid tracks `fid_count`.
    SEELE_ASSERT(dir.children.insert(node), "MemFs::create() duplicate child name");
    ++dir.id.version;

    [[maybe_unused]] MemNode* dead_dir = release_fid_node_locked(&dir);
    SEELE_ASSERT(dead_dir == nullptr, "MemFs::create() unexpectedly freed live dir");
    entry->node = node;
    ++node->fid_count;
    entry->is_open = true;
    entry->open_mode = mode;
    return node->id;
}

Result<std::size_t> MemFs::read(FidId fid, uint64_t offset, std::span<std::byte> out) noexcept {
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr && entry->is_open && can_read(entry->open_mode),
                 "MemFs::read() invalid fid or open mode");
    MemNode& node = *entry->node;
    if(fs::is_dir(node.id)) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(out.empty() || offset >= node.length) {
        return 0;
    }

    const uint64_t available = node.length - offset;
    const std::size_t to_read = static_cast<std::size_t>(std::min<uint64_t>(available, out.size()));
    constexpr uint64_t CS = mem_chunk::DATA_SIZE;

    const std::size_t start_idx = static_cast<std::size_t>(offset / CS);
    std::size_t chunk_off = static_cast<std::size_t>(offset % CS);
    auto it = chunk_at(node.chunks, start_idx);

    std::size_t copied = 0;
    while(copied < to_read && it != node.chunks.end()) {
        const std::size_t n = std::min(to_read - copied, CS - chunk_off);
        std::copy_n(it->data.data() + chunk_off, n, out.data() + copied);
        copied += n;
        chunk_off = 0;
        ++it;
    }
    SEELE_ASSERT(copied == to_read, "MemFs::read() chunk list shorter than length");
    return copied;
}

Result<std::size_t> MemFs::write(FidId fid,
                                 uint64_t offset,
                                 std::span<const std::byte> data) noexcept {
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr && entry->is_open && can_write(entry->open_mode),
                 "MemFs::write() invalid fid or open mode");
    MemNode& node = *entry->node;
    if(fs::is_dir(node.id)) {
        return std::unexpected(uapi::err::ISDIR);
    }
    if(data.empty()) {
        return 0;
    }

    if(has_flag(entry->open_mode, OpenMode::Append)) {
        offset = node.length;
    }
    if(data.size() > std::numeric_limits<uint64_t>::max() - offset) {
        return std::unexpected(uapi::err::INVAL);
    }
    const uint64_t end = offset + data.size();
    if(end > MAX_FILE_SIZE) {
        return std::unexpected(uapi::err::NOSPC);
    }
    if(end > node.length) {
        resize_chunks_locked(node, end);
    }

    constexpr uint64_t CS = mem_chunk::DATA_SIZE;
    const std::size_t start_idx = static_cast<std::size_t>(offset / CS);
    std::size_t chunk_off = static_cast<std::size_t>(offset % CS);
    auto it = chunk_at(node.chunks, start_idx);

    std::size_t copied = 0;
    while(copied < data.size() && it != node.chunks.end()) {
        const std::size_t n = std::min(data.size() - copied, CS - chunk_off);
        std::copy_n(data.data() + copied, n, it->data.data() + chunk_off);
        copied += n;
        chunk_off = 0;
        ++it;
    }
    SEELE_ASSERT(copied == data.size(), "MemFs::write() chunk list shorter than length");
    ++node.id.version;
    return copied;
}

Result<std::size_t> MemFs::read_dir(FidId fid, uint64_t offset, std::span<dir_entry> out) noexcept {
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr && entry->is_open && can_read(entry->open_mode),
                 "MemFs::read_dir() invalid fid or open mode");
    MemNode& dir = *entry->node;
    if(!fs::is_dir(dir.id)) {
        return std::unexpected(uapi::err::NOTDIR);
    }
    if(out.empty() || offset >= dir.children.size()) {
        return 0;
    }

    auto it = dir.children.begin();
    for(uint64_t i = 0; i < offset && it != dir.children.end(); ++i) {
        ++it;
    }

    std::size_t count = 0;
    while(count < out.size() && it != dir.children.end()) {
        fill_stat(*it, out[count]);
        ++count;
        ++it;
    }
    return count;
}

Result<stat_info> MemFs::stat(FidId fid) noexcept {
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr, "MemFs::stat() unknown fid");
    stat_info info;
    fill_stat(*entry->node, info);
    return info;
}

Result<void> MemFs::wstat(FidId fid, const stat_update& update) noexcept {
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr, "MemFs::wstat() unknown fid");
    MemNode& node = *entry->node;

    // Validate every requested field before mutating node state.
    if(update.name.has_value()) {
        const std::string_view new_name = update.name->view();
        if(node.parent == nullptr) {
            return std::unexpected(node.unlinked ? uapi::err::NOENT : uapi::err::INVAL);
        }
        if(!is_valid_name(new_name)) {
            return std::unexpected(uapi::err::INVAL);
        }
        if(new_name != node.name.view()) {
            if(find_child_locked(*node.parent, new_name) != nullptr) {
                return std::unexpected(uapi::err::EXIST);
            }
        }
    }

    if(update.mode.has_value()) {
        if(fs::is_dir(*update.mode) != fs::is_dir(node.id)) {
            return std::unexpected(uapi::err::INVAL);
        }
    }

    if(update.length.has_value()) {
        if(fs::is_dir(node.id)) {
            return std::unexpected(uapi::err::ISDIR);
        }
        if(*update.length > MAX_FILE_SIZE) {
            return std::unexpected(uapi::err::NOSPC);
        }
        resize_chunks_locked(node, *update.length);
    }

    if(update.name.has_value()) {
        if(update.name->view() != node.name.view()) {
            node.parent->children.erase(&node);
            node.name = *update.name;
            SEELE_ASSERT(node.parent->children.insert(&node),
                         "MemFs::wstat() duplicate child name on rename");
        }
        ++node.parent->id.version;
    }
    if(update.mode.has_value()) {
        node.mode = (fs::is_dir(node.id) ? Mode::Dir : Mode::None) | perm_bits(*update.mode);
    }
    if(update.mtime.has_value()) {
        node.mtime = *update.mtime;
    }
    ++node.id.version;
    return {};
}

Result<void> MemFs::remove(FidId fid) noexcept {
    LockGuard guard{m_lock};
    mem_fid* entry = find_fid_locked(fid);
    SEELE_ASSERT(entry != nullptr, "MemFs::remove() unknown fid");
    MemNode& node = *entry->node;
    if(node.parent == nullptr) {
        return std::unexpected(node.unlinked ? uapi::err::NOENT : uapi::err::BUSY);
    }
    if(fs::is_dir(node.id) && !node.children.empty()) {
        return std::unexpected(uapi::err::NOTEMPTY);
    }

    MemNode* parent = node.parent;
    parent->children.erase(&node);
    node.parent = nullptr;
    node.unlinked = true;
    ++parent->id.version;
    // `entry` still holds a fid reference (`node.fid_count >= 1`), so final
    // deletion waits until the last referencing fid is walked away or clunked.
    return {};
}

void MemFs::clunk(FidId fid) noexcept {
    if(fid == INVALID_FID) {
        return;
    }
    mem_fid* removed = nullptr;
    MemNode* dead_node = nullptr;
    {
        LockGuard guard{m_lock};
        removed = find_fid_locked(fid);
        SEELE_ASSERT(removed != nullptr, "MemFs::clunk() unknown or double-clunked fid");
        m_fids.erase(removed);
        dead_node = release_fid_node_locked(removed->node);
    }
    delete removed;
    delete dead_node;
}

}  // namespace fs
