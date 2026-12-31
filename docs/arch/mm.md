# 内存管理与虚拟地址空间（Sv39）

本文记录 Sv39 虚拟地址空间布局、共享内核根页表冻结策略、共享内核栈窗口、用户态拷贝边界及物理页与堆的分工。接口契约与实现细节见 [vm.h](../../kernel/mm/vm.h)、[sv39.h](../../kernel/mm/sv39.h)、[kalloc.h](../../kernel/mm/kalloc.h) 与 [heap.h](../../kernel/mm/heap.h)。

## Sv39 地址空间布局

内核采用恒等 direct map（`PAGE_OFFSET = 0`）。direct map 贪心使用 1 GiB / 2 MiB / 4 KiB 大页，用户空间 `vm::u` 固定使用 4 KiB 页。

| Sv39 根项        | 范围与用途                                                                                        |
| ---------------- | ------------------------------------------------------------------------------------------------- |
| 0–127            | direct-map 窗口 `[0, 128 GiB)`，映射内核镜像、启动栈、RAM 与 MMIO                                 |
| 128–255          | 进程私有用户空间 `[0x0000_0020_0000_0000, 0x0000_0040_0000_0000)`（128 GiB，`PTE_U=1`，4 KiB 页） |
| 256              | 共享内核堆（`HEAP_BASE`），12 个 64 MiB 小对象 arena（共 768 MiB），按页增长                      |
| 257–507、509–511 | 保留未用                                                                                          |
| 508              | 共享线程内核栈窗口（`STACK_WINDOW_BASE`，1 GiB），每线程独占带 guard 页的栈槽                     |

- **direct-map 内容**：内核镜像按 W^X 映射，启动栈另行按 RW 映射。其余 RAM、保留区与 MMIO 在扣除内核镜像、启动栈、物理 0 页与 `no-map` 保留区后映射在该窗口内。
- **翻译函数范围**：`vm::k::p2v()` 与 `v2p()` 仅限 direct-map 区间，不得用于用户地址、高位堆或内核栈。

## 核心设计取舍

- **共享内核根项冻结**：`vm::k::init()` 构建 direct map（根项 0–127）并为堆（256）与栈窗口（508）预建 level-1 表后冻结所有共享根项。`vm::create_process_pagetable()` 原样复制共享根项、独享 128–255，运行期堆与栈扩展仅修改下级页表，无需跨进程同步根项。
- **无锁 direct-map 翻译快路径**：`vm::k::translate()` 对冻结的 direct-map 根项（0–127）走无锁快路径。仅访问高位动态子树时才获取 `g_kernel_pt_lock`。
- **共享内核栈窗口且回收不撤映射**：所有线程栈位于根项 508 共享子树，跨 hart、跨进程与中断上下文都能安全访问阻塞线程栈上的 `WaitQueue::waiter`。栈槽回收仅挂回空闲链而不撤销页表映射，避免在尚无跨 hart TLB shootdown 时出现陈旧翻译。
- **保持 `sstatus.SUM = 0` 的软件页表拷贝**：内核全程禁止直接解引用用户虚拟地址。`vm::copy_from_user()` 与 `copy_to_user()` 通过软件遍历目标进程页表并校验 `PTE_V | PTE_U` 及权限后，经 direct-map 完成拷贝。
- **物理页与小对象堆分工**：buddy 物理页分配器管理页级内存，经 `phymem::UniquePage` / `PageBlock` 显式携带块大小且无引用计数。高位小对象堆仅服务 `≤ 1024` 字节对象且不归还数据页。

## 跨模块不变量

- 高位堆与线程栈窗口仅在 `vm::enable()` 后有效，分页前的使用限制见 [architecture.md](../architecture.md)。
- DTB 自身已记入保留区，防止物理池误分配。保留内存表的超限处理见 [architecture.md](../architecture.md)。
- `mmio::map()` 仅借用 `vm::k::init()` 已建好的 direct-map 别名，不新建页表项。
- DMA 缓冲区的高位地址翻译会获取 `g_kernel_pt_lock`，因此必须先于设备自旋锁完成，锁序见 [architecture.md](../architecture.md)。
