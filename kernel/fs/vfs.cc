#include "fs/vfs.h"

#include <atomic>
#include <utility>

#include "dev/char_registry.h"
#include "diag/panic.h"
#include "fs/chan.h"
#include "fs/devfs.h"
#include "fs/fatfs/fatfs.h"
#include "fs/memfs.h"
#include "fs/namespace.h"
#include "fs/open_file.h"
#include "mm/heap.h"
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

namespace {

// Kernel-lifetime borrowed root namespace pointer holding one leaked `RefPtr`
// reference (avoids a global `RefPtr` static destructor / `__cxa_atexit`).
std::atomic<Namespace*> g_root_ns{nullptr};

}  // namespace

void init() noexcept {
    SEELE_ASSERT(g_root_ns.load(std::memory_order_relaxed) == nullptr,
                 "fs::init() called more than once");

    RefPtr<MemFs> root_fs = MemFs::make();
    auto ns_res = Namespace::make(std::move(root_fs));
    if(!ns_res.has_value()) {
        SEELE_PANIC("fs: failed to create root namespace (err={})", ns_res.error());
    }

    RefPtr<Namespace> ns = std::move(*ns_res);
    if(auto res = ns->mkdir("/dev"); !res.has_value()) {
        SEELE_PANIC("fs: failed to create /dev (err={})", res.error());
    }

    RefPtr<DevFs> dev_fs = DevFs::make(dev::active_char());
    if(auto res = ns->mount("/dev", std::move(dev_fs)); !res.has_value()) {
        SEELE_PANIC("fs: failed to mount /dev (err={})", res.error());
    }

    g_root_ns.store(ns.leak(), std::memory_order_release);
}

RefPtr<Namespace> root_namespace() noexcept {
    Namespace* const ns = g_root_ns.load(std::memory_order_acquire);
    SEELE_ASSERT(ns != nullptr, "fs::root_namespace() called before fs::init()");
    return RefPtr<Namespace>::retain(ns);
}

}  // namespace fs
