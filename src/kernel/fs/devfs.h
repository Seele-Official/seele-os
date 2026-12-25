#pragma once

// Read-only static device filesystem (`DevFs`) mounted at `/dev`.
//
// Exposes `/dev/console`, `/dev/null`, and `/dev/zero` as `QidType::Stream`
// nodes backed by an inline fixed-capacity fid slot array (zero per-fid heap
// allocations). Blocking console I/O releases `DevFs::m_lock` before invoking
// `dev::CharDevice::read()` / `write()`.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "dev/char_device.h"
#include "fs/filesystem.h"
#include "fs/lock.h"
#include "fs/types.h"
#include "mm/heap.h"
#include "util/ref_ptr.h"
#include "util/result.h"

namespace fs {

class DevFs final : public Filesystem {
public:
    static constexpr std::size_t MAX_FIDS = 128;

    ~DevFs() noexcept override;

    DevFs(const DevFs&) = delete;
    DevFs& operator= (const DevFs&) = delete;
    DevFs(DevFs&&) = delete;
    DevFs& operator= (DevFs&&) = delete;

    // Create a `DevFs` instance borrowing optional `console` (kernel-lifetime
    // device pointer; nullptr causes `/dev/console` I/O to return NODEV).
    [[nodiscard]] static RefPtr<DevFs> make(dev::CharDevice* console = nullptr) noexcept;

    [[nodiscard]] Result<attach_result> attach() noexcept override;
    [[nodiscard]] Result<FidId> clone(FidId fid) noexcept override;
    [[nodiscard]] Result<qid> walk_one(FidId fid, std::string_view name) noexcept override;
    [[nodiscard]] Result<qid> open(FidId fid, OpenMode mode) noexcept override;
    [[nodiscard]] Result<qid>
        create(FidId dir_fid, std::string_view name, OpenMode mode, Mode perm) noexcept override;
    [[nodiscard]] Result<std::size_t> read(FidId fid,
                                           uint64_t offset,
                                           std::span<std::byte> out) noexcept override;
    [[nodiscard]] Result<std::size_t> write(FidId fid,
                                            uint64_t offset,
                                            std::span<const std::byte> data) noexcept override;
    [[nodiscard]] Result<std::size_t> read_dir(FidId fid,
                                               uint64_t offset,
                                               std::span<dir_entry> out) noexcept override;
    [[nodiscard]] Result<stat_info> stat(FidId fid) noexcept override;
    [[nodiscard]] Result<void> wstat(FidId fid, const stat_update& update) noexcept override;
    [[nodiscard]] Result<void> remove(FidId fid) noexcept override;
    void clunk(FidId fid) noexcept override;

private:
    enum class Node : uint8_t {
        Root = 1,
        Console = 2,
        Null = 3,
        Zero = 4,
    };

    struct fid_slot {
        uint16_t gen = 0;
        uint8_t node = 0;
        uint8_t flags = 0;
    };

    static_assert(sizeof(fid_slot) == 4);

    explicit DevFs(dev::CharDevice* console) noexcept;

    [[nodiscard]] fid_slot* find_slot_locked(FidId fid) noexcept;
    [[nodiscard]] Result<FidId> alloc_slot_locked(Node node) noexcept;

    [[nodiscard]] static qid qid_for(Node node) noexcept;
    [[nodiscard]] static stat_info stat_for(Node node) noexcept;

    mutable FsMutex m_lock{};
    dev::CharDevice* m_console = nullptr;
    std::array<fid_slot, MAX_FIDS> m_slots{};
};

static_assert(sizeof(DevFs) <= heap::MAX_SIZE, "DevFs must fit within kernel heap::MAX_SIZE");

}  // namespace fs
