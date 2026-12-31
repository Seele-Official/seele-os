#include "fs/vfs.h"

#include <atomic>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "dev/block_registry.h"
#include "dev/char_registry.h"
#include "diag/console.h"
#include "diag/panic.h"
#include "fs/chan.h"
#include "fs/devfs.h"
#include "fs/fatfs/fatfs.h"
#include "fs/memfs.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "gpt/gpt.h"
#include "io/block_device.h"
#include "mm/heap.h"
#include "uapi/syscall.h"
#include "util/assert.h"

namespace fs {

static_assert(sizeof(Chan) <= heap::MAX_SIZE, "Chan must fit within kernel heap::MAX_SIZE");
static_assert(sizeof(OpenFile) <= heap::MAX_SIZE, "OpenFile must fit within kernel heap::MAX_SIZE");
static_assert(sizeof(DevFs) <= heap::MAX_SIZE, "DevFs must fit within kernel heap::MAX_SIZE");
static_assert(Namespace::max_alloc_size() <= heap::MAX_SIZE,
              "Namespace allocations must fit within kernel heap::MAX_SIZE");
static_assert(MemFs::max_alloc_size() <= heap::MAX_SIZE,
              "MemFs allocations must fit within kernel heap::MAX_SIZE");
static_assert(FatFs::MAX_ALLOC_SIZE <= heap::MAX_SIZE,
              "FatFs allocations must fit within kernel heap::MAX_SIZE");
static_assert(std::is_trivially_destructible_v<io::PartitionBlockDevice>,
              "global root PartitionBlockDevice must be trivially destructible");

namespace {

// Kernel-lifetime borrowed root namespace pointer holding one leaked `RefPtr`
// reference (avoids a global `RefPtr` static destructor / `__cxa_atexit`).
std::atomic<Namespace*> g_root_ns{nullptr};

// Kernel-lifetime partition slice backing the mounted root `FatFs`.
std::optional<io::PartitionBlockDevice> g_root_part{std::nullopt};

[[nodiscard]] RefPtr<FatFs> mount_root_fatfs() noexcept {
    const auto devices = dev::block_devices();
    for(const dev::block_entry& entry: devices) {
        if(entry.device == nullptr) {
            continue;
        }
        const auto tbl = gpt::parse(*entry.device);
        if(!tbl.has_value()) {
            continue;
        }
        for(const gpt::partition& part: gpt::entries(*tbl)) {
            if(part.type_guid != gpt::GUID_RISCV64_ROOT) {
                continue;
            }
            const auto slice = gpt::slice_partition(*entry.device, part);
            if(!slice.has_value()) {
                SEELE_PANIC("fs: failed to slice root partition '{}' on {} part {} (err={})",
                            part.name.view(),
                            entry.name.view(),
                            part.index,
                            slice.error());
            }
            g_root_part.emplace(*slice);
            auto root_fs = FatFs::mount(*g_root_part);
            if(!root_fs.has_value()) {
                SEELE_PANIC("fs: failed to mount FatFs rootfs '{}' on {} part {} (err={})",
                            part.name.view(),
                            entry.name.view(),
                            part.index,
                            root_fs.error());
            }
            LOG_INFO("fs: mounted FatFs rootfs '{}' on {} part {} (LBAs {}..{})",
                     part.name.view(),
                     entry.name.view(),
                     part.index,
                     part.first_lba,
                     part.last_lba);
            return std::move(*root_fs);
        }
    }

    SEELE_PANIC("fs: no GPT riscv64-root partition found across {} block device(s)",
                devices.size());
}

void ensure_dir_and_mount(Namespace& ns, std::string_view path, RefPtr<Filesystem> fs) noexcept {
    if(auto res = ns.mkdir(path); !res.has_value() && res.error() != uapi::err::EXIST) {
        SEELE_PANIC("fs: failed to create {} (err={})", path, res.error());
    }
    if(auto res = ns.mount(path, std::move(fs)); !res.has_value()) {
        SEELE_PANIC("fs: failed to mount {} (err={})", path, res.error());
    }
}

}  // namespace

void init() noexcept {
    SEELE_ASSERT(g_root_ns.load(std::memory_order_relaxed) == nullptr,
                 "fs::init() called more than once");

    RefPtr<FatFs> root_fs = mount_root_fatfs();
    auto ns_res = Namespace::make(std::move(root_fs));
    if(!ns_res.has_value()) {
        SEELE_PANIC("fs: failed to create root namespace (err={})", ns_res.error());
    }

    RefPtr<Namespace> ns = std::move(*ns_res);
    ensure_dir_and_mount(*ns, "/dev", DevFs::make(dev::active_char()));
    ensure_dir_and_mount(*ns, "/tmp", MemFs::make());

    g_root_ns.store(ns.leak(), std::memory_order_release);
}

RefPtr<Namespace> root_namespace() noexcept {
    Namespace* const ns = g_root_ns.load(std::memory_order_acquire);
    SEELE_ASSERT(ns != nullptr, "fs::root_namespace() called before fs::init()");
    return RefPtr<Namespace>::retain(ns);
}

}  // namespace fs
