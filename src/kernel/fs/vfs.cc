#include "fs/vfs.h"

#include <atomic>
#include <utility>

#include "dev/char_device.h"
#include "diag/panic.h"
#include "fs/devfs.h"
#include "fs/memfs.h"
#include "util/assert.h"

namespace fs {

namespace {

// Kernel-lifetime borrowed root namespace pointer holding one manually retained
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

    Namespace* const raw = ns.get();
    raw->retain();
    g_root_ns.store(raw, std::memory_order_release);
}

RefPtr<Namespace> root_namespace() noexcept {
    Namespace* const ns = g_root_ns.load(std::memory_order_acquire);
    SEELE_ASSERT(ns != nullptr, "fs::root_namespace() called before fs::init()");
    return RefPtr<Namespace>::retain(ns);
}

}  // namespace fs
