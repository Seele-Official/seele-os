# 虚拟文件系统（VFS）

本文记录 Plan 9 风格对称 VFS 模型、路径与卸载语义、流设备旁路、双端一致性与 VFS 锁序。接口契约与内部结构见 [filesystem.h](../../libs/fs/filesystem.h)、[namespace.h](../../libs/fs/namespace.h)、[chan.h](../../libs/fs/chan.h)、[open_file.h](../../libs/fs/open_file.h)、[memfs.h](../../libs/fs/memfs.h)、[devfs.h](../../libs/fs/devfs.h)、[fatfs.h](../../libs/fs/fatfs/fatfs.h)、[lock.h](../../libs/fs/lock.h) 与 [vfs.h](../../kernel/fs/vfs.h)。

## 核心抽象与根命名空间

- **对称后端协议**：`Namespace`、`Chan` 与 `OpenFile` 仅经 9P 风格的 `Filesystem` 接口与 move-only RAII `OwnedFid` 访问后端，不依赖具体文件系统实现。
- **路径游标与打开会话分离**：`Chan` 是不可变的未打开路径游标。`OpenFile` 是带同步偏移游标的已打开会话，直接存入进程 `FdTable`。
- **无 `cwd` 的挂载命名空间**：`Namespace` 按 `(Filesystem*, qid.path)` 维护挂载表，自身不保存 `cwd`。相对路径基准 `Chan` 由调用方（如 `Process`）显式传入。
- **根分区定位**：`fs::init()` 在开中断的 `kernel_init` 线程中扫描已注册块设备，解析 GPT 并定位 `gpt::GUID_RISCV64_ROOT` 分区。分区切片保存为静态、平凡可析构的 `io::PartitionBlockDevice`。
- **根命名空间装配**：`fs::init()` 将根分区上的 `FatFs` 挂载为 `/`，再在 `/dev` 与 `/tmp` 分别挂载 `DevFs` 与 `MemFs`。
- **根 `Namespace` 不析构**：根 `Namespace` 经 `RefPtr::leak()` 转为裸指针保存，避免引入全局析构（`__cxa_atexit`）。
- **根文件系统失败语义**：`fs::init()` 在缺少 `riscv64-root` 分区或任一挂载步骤失败时 panic。

## 关键设计取舍

- **词法 `..` 归约**：设计上不含符号链接与硬链接，`..` 一律基于 `Chan` 的规范绝对路径做词法归约，见 [path.h](../../libs/util/path.h)。
- **分离式（detach）卸载**：`unmount()` 仅在目标挂载下方存在嵌套子挂载时返回 `BUSY`。其余情况直接摘除挂载项，已持有的 `Chan` 与 `OpenFile` 经引用计数继续有效。
- **流设备旁路（`QidType::Stream`）**：`DevFs` 将 `/dev/console`、`/dev/null` 与 `/dev/zero` 标记为流节点。`OpenFile` 对流节点绕过 `OpenFile::m_lock` 直接透传底层设备，避免阻塞的控制台读写互相卡死或无法响应 `kill`。
- **流节点不可定位**：流节点的 `seek()`、`pread()` 与 `pwrite()` 返回 `SPIPE`。
- **多端一致构建**：[lock.h](../../libs/fs/lock.h) 借 `LockGuard` 与 `SEELE_FS_MUTEX_TARGET` 注入的 `fs/mutex_backend.h` 适配互斥锁后端：
    - 内核注入 `kernel_fs_mutex`（[mutex_backend.h](../../kernel/fs/backend/fs/mutex_backend.h)），映射为 `::Mutex`。
    - 宿主机与 N-API 注入 `fs_mutex_host`（[mutex_backend.h](../../libs/fs/host/fs/mutex_backend.h)），映射为 `std::mutex`。
- **堆对象尺寸约束**：VFS、`MemFs`、`DevFs` 与 `FatFs` 分配尺寸受 `heap::MAX_SIZE` 约束的 `static_assert` 集中放在 [vfs.cc](../../kernel/fs/vfs.cc)，避免 `libs/fs/` 反向依赖内核堆头文件。

## 锁序与并发不变量

- VFS 锁序为 `Namespace::m_lock → OpenFile::m_lock → Filesystem`。
- 持 `Namespace::m_lock` 期间严禁调用任何 `Filesystem` 虚方法，也不得释放 `Chan`、`Filesystem` 或挂载节点的最后一个 `RefPtr`，以防持锁重入 `clunk()`。
- `DevFs::m_lock` 仅保护槽位表，调用 `io::CharDevice` 前必须释放。
- 内核下 `FsMutex` 为可睡眠互斥锁，严禁在无当前线程、关中断（`SIE = 0`）、`idle` 或持自旋锁的上下文加锁。
