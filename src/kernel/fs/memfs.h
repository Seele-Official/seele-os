#pragma once

// In-memory read-write filesystem (`MemFs`) implementing the 9P-aligned
// `Filesystem` interface.
//
// `MemFs` encodes `mem_fid*` directly inside `FidToken`; callers must pass live
// tokens issued by this `MemFs` instance. File payloads are stored as intrusive
// chains of 512-byte `mem_chunk` blocks and all internal structs stay within
// `heap::MAX_SIZE` so `MemFs` compiles identically for both host tests and the
// RV64GC kernel.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "fs/filesystem.h"
#include "fs/lock.h"
#include "fs/types.h"
#include "mm/heap.h"
#include "util/list.h"
#include "util/rbtree.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {

class MemFs final : public Filesystem {
public:
    static constexpr uint64_t MAX_FILE_SIZE = 16ULL * 1024 * 1024;

    ~MemFs() noexcept override;

    MemFs(const MemFs&) = delete;
    MemFs& operator= (const MemFs&) = delete;
    MemFs(MemFs&&) = delete;
    MemFs& operator= (MemFs&&) = delete;

    [[nodiscard]] static RefPtr<MemFs> make() noexcept;

    [[nodiscard]] Result<attach_result> attach() noexcept override;
    [[nodiscard]] Result<FidToken> clone(FidToken token) noexcept override;
    [[nodiscard]] Result<qid> walk_one(FidToken token, std::string_view name) noexcept override;
    [[nodiscard]] Result<qid> open(FidToken token, OpenMode mode) noexcept override;
    [[nodiscard]] Result<qid> create(FidToken dir_token,
                                     std::string_view name,
                                     OpenMode mode,
                                     Mode perm) noexcept override;
    [[nodiscard]] Result<std::size_t> read(FidToken token,
                                           uint64_t offset,
                                           std::span<std::byte> out) noexcept override;
    [[nodiscard]] Result<std::size_t> write(FidToken token,
                                            uint64_t offset,
                                            std::span<const std::byte> data) noexcept override;
    [[nodiscard]] Result<std::size_t> read_dir(FidToken token,
                                               uint64_t offset,
                                               std::span<dir_entry> out) noexcept override;
    [[nodiscard]] Result<stat_info> stat(FidToken token) noexcept override;
    [[nodiscard]] Result<void> wstat(FidToken token, const stat_update& update) noexcept override;
    [[nodiscard]] Result<void> remove(FidToken token) noexcept override;
    void clunk(FidToken token) noexcept override;

private:
    struct mem_chunk {
        static constexpr std::size_t DATA_SIZE = 512;

        IntrusiveLink<mem_chunk> link{};
        std::array<std::byte, DATA_SIZE> data{};
    };

    struct MemNode {
        ~MemNode() noexcept;

        struct ChildNameKey {
            [[nodiscard]] constexpr std::string_view operator() (const MemNode& n) const noexcept {
                return n.name.view();
            }
        };

        IntrusiveRbNode<MemNode> sibling_node{};
        qid id{};
        Mode mode = Mode::None;
        uint64_t length = 0;
        uint64_t mtime = 0;
        NameBuf name{};
        MemNode* parent = nullptr;
        uint32_t fid_count = 0;
        bool unlinked = false;
        IntrusiveRbTree<MemNode, ChildNameKey, &MemNode::sibling_node> children{};
        IntrusiveList<mem_chunk, &mem_chunk::link> chunks{};
    };

    struct mem_fid {
        IntrusiveLink<mem_fid> link{};
        MemFs* owner = nullptr;
        MemNode* node = nullptr;
        bool is_open = false;
        OpenMode open_mode = OpenMode::Read;
    };

    static_assert(sizeof(mem_chunk) <= heap::MAX_SIZE,
                  "mem_chunk must fit within kernel heap::MAX_SIZE");
    static_assert(sizeof(MemNode) <= heap::MAX_SIZE,
                  "MemNode must fit within kernel heap::MAX_SIZE");
    static_assert(sizeof(mem_fid) <= heap::MAX_SIZE,
                  "mem_fid must fit within kernel heap::MAX_SIZE");

    explicit MemFs(MemNode* root) noexcept;

    [[nodiscard]] static FidToken encode_fid(mem_fid* entry) noexcept;
    [[nodiscard]] mem_fid& resolve_fid_locked(FidToken token) noexcept;
    [[nodiscard]] mem_fid* alloc_fid_locked(MemNode* node) noexcept;
    [[nodiscard]] static MemNode* release_fid_node_locked(MemNode* node) noexcept;
    [[nodiscard]] static MemNode* find_child_locked(MemNode& dir, std::string_view name) noexcept;
    static void resize_chunks_locked(MemNode& node, uint64_t new_length) noexcept;
    static void free_chunks(MemNode& node) noexcept;
    static void fill_stat(const MemNode& node, stat_info& out) noexcept;
    static void destroy_subtree(MemNode* node) noexcept;

    mutable FsMutex m_lock{};
    MemNode* m_root = nullptr;
    uint64_t m_next_qid_path = 2;
    IntrusiveList<mem_fid, &mem_fid::link> m_fids{};
};

static_assert(sizeof(MemFs) <= heap::MAX_SIZE, "MemFs must fit within kernel heap::MAX_SIZE");

}  // namespace fs
