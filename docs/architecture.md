# 系统架构

本文只记录源码局部难以直接看清的跨模块视图：分层边界、启动时序、虚拟地址空间、核心设计取舍、全局不变量与当前边界。各子系统的接口契约、结构体布局与实现细节以对应头文件与源文件注释为准。

## 设计原则

- **自主完成 M-mode 引导**：QEMU 以 `-bios none` 启动，内核自行配置 PMP、trap 委托、计数器访问与 Sstc，经 `mret` 进入 S-mode。
- **freestanding 运行时**：不链接宿主运行时，仅使用工具链 freestanding 头文件与仓库自带运行时符号；编译约束与运行时归属见 [build.md](build.md)。
- **启动期建立静态拓扑**：内存区域、设备、平台表、系统进程与初始线程均在启动期建立；运行期支持内核堆按需增长以及用户进程/线程的创建与退出即时回收。
- **固定容量与显式失败**：平台表采用构建期固定容量（见 [cmake/KernelConfig.cmake](../cmake/KernelConfig.cmake)）；`usable`、设备与 hart 等发现表超限时告警并截断，保留内存（`reserved` / `no-map`）先原地归并压缩、仍超限或地址回绕时直接 panic（防止误分配或映射保留区），注册接口返回失败，页表或线程栈等关键资源耗尽时 panic。

## 模块分层与依赖边界

```text
boot/start.S → boot/start.cc          M-mode：选栈、cpuid、机器状态
                │ mret
                ▼
kmain.cc                              S-mode 启动编排
  ├─ fdt                              只读设备树解析
  ├─ platform                         早期 console、内存/hart/设备发现、MMIO
  ├─ mm                               物理页 → Sv39 页表 → 堆与线程栈
  ├─ dev                              设备类抽象与活动设备绑定（char/power/block）
  ├─ drivers                          控制器与外设 probe、串口、关机与 VirtIO 块设备
  ├─ arch                             RISC-V CSR、hart 标识与 trap 入口
  └─ proc + sched + concurrency       进程/线程、ELF64、系统调用、调度与同步原语

diag                                  同步日志、紧急输出、panic 与帧指针回溯
fs                                    Plan 9 风格对称 VFS 与 MemFs（已编译链接，暂未接入 proc）
util + libc + cxx + user/crt          共享 freestanding 工具与运行时
```

| 边界               | 约定                                                                                                                                                                                                                                                                                      | 权威入口                                                                                                                                                                                                                                |
| ------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| FDT → 平台 → 驱动  | `fdt/` 与 `platform/` 严格位于 `drivers/` 之下（禁止反向包含）；`Device` 仅保存 FDT 偏移，驱动不直接包含 `fdt.h`                                                                                                                                                                          | [fdt.h](../src/kernel/fdt/fdt.h)、[device.h](../src/kernel/platform/device.h)、[registry.h](../src/kernel/drivers/registry.h)                                                                                                           |
| 平台 → VM / MMIO   | `vm::k::init()` 映射启动期发现的 RAM 与设备 MMIO；`mmio::map()` 仅借用已建好的 direct-map 别名，不新建页表项                                                                                                                                                                              | [vm.h](../src/kernel/mm/vm.h)、[mmio.h](../src/kernel/platform/mmio.h)                                                                                                                                                                  |
| 控制器/设备 → trap | 控制器实现 `trap::ExternalController`，外设实现 `trap::ExternalHandler`；`trap` 不依赖具体硬件类型                                                                                                                                                                                        | [trap.h](../src/kernel/arch/trap.h)、[plic.cc](../src/kernel/drivers/irq/plic.cc)                                                                                                                                                       |
| 驱动 → 设备抽象    | 通过无 RTTI 的 `Implements` / `interface_cast` 非互斥暴露 `console::Sink`、`dev::CharDevice`、`dev::PowerDevice` 与 `dev::BlockDevice`；`drivers::probe_result` 区分 `Bound` / `Absent` / `Failed`（后二者回滚驱动私有 arena），`drivers::alloc_private<T>()` 供总线分发器按需分配        | [interface.h](../src/util/interface.h)、[console_sink.h](../src/kernel/diag/console_sink.h)、[char_device.h](../src/kernel/dev/char_device.h)、[power.h](../src/kernel/dev/power.h)、[block_device.h](../src/kernel/dev/block_device.h) |
| 内核 ↔ 用户态      | 静态 ELF64 经 `#embed` 嵌入内核；通过 RISC-V `ecall` ABI、共享 UAPI（由 C++26 反射遍历 `uapi::abi` 注解声明自动生成分发表与用户态桩）与每进程句柄表交互                                                                                                                                   | [syscall.h](../src/uapi/syscall.h)、[syscall_decl.h](../src/uapi/syscall_decl.h)、[syscall_table.h](../src/uapi/syscall_table.h)、[handle_table.h](../src/kernel/proc/handle_table.h)、[process.h](../src/kernel/proc/process.h)        |
| VFS ↔ 文件系统实现 | `Namespace`、`Chan` 与 `OpenFile` 仅经 9P 风格 `Filesystem` 接口与 `OwnedFid` 交互，不依赖具体后端；[lock.h](../src/kernel/fs/lock.h) 借 `FsMutex` 适配内核 `Mutex` 与宿主机 `std::mutex`，使 `fs/` 可直接经 `test-host` 验证（当前含 `MemFs`，尚未接入 `Process`/`HandleTable`/syscall） | [filesystem.h](../src/kernel/fs/filesystem.h)、[namespace.h](../src/kernel/fs/namespace.h)、[chan.h](../src/kernel/fs/chan.h)、[open_file.h](../src/kernel/fs/open_file.h)、[memfs.h](../src/kernel/fs/memfs.h)                         |

## 启动与交接顺序

启动编排入口为 [kmain.cc](../src/kernel/kmain.cc)。分页与堆的前置顺序固定，启动上下文到线程上下文的交接为单向过程。

### boot hart（硬件 hart 0，`cpuid = 0`）

| 阶段           | 关键动作                                                                                                                                                 | 完成后满足的前置条件                                     |
| -------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------------- |
| M-mode 入口    | [boot/start.S](../src/kernel/boot/start.S) 分配 boot 栈、置 `tp = 0`；[boot/start.cc](../src/kernel/boot/start.cc) 配置机器状态并以 `satp = 0` 进 S-mode | 具备可用栈，物理 RAM 与 MMIO 可直访，全局 C++ 对象未构造 |
| 早期发现       | 清 `.bss`、`cxx::init()` 执行 `.init_array`；`platform::init()` 绑定 DTB、尽力挂接 early console 并枚举拓扑与设备                                        | DTB、内存表与设备资源表只读就绪；early console 可输出    |
| 内存与分页     | `phymem::init()`、`vm::k::init()`、`vm::enable(vm::k::pagetable())`                                                                                      | 物理页可分配，共享内核根项冻结，高位堆与内核栈窗口可用   |
| 内核对象与驱动 | `proc::init()` 建立 `PID 0` 系统进程并创建 `idle`；`drivers::probe_all()` 按 `Core → Device → Late` 探测并挂接正式外设                                   | 外部中断、正式串口与关机设备就绪                         |
| 初始线程与发布 | 默认构建在存在活跃 `dev::CharDevice` 时加载 `#embed` 的 `shell`（测试构建入队 `ktest`）；以 release 内存序发布 `g_started` 并切入 `idle()`               | secondary 可继续启动；boot 上下文不再恢复                |

### secondary hart（原子分配稠密 `cpuid = 1, 2, ...`）

secondary 完成 M-mode 交接后 acquire 等待 `g_started`，随后直接启用共享内核根表 `vm::k::pagetable()`，在系统进程 `proc::kernel_proc()` 内创建各自的 `idle`（测试构建额外入队 `ktest` 工作线程）并切入 `idle()`；不重复平台发现、驱动 probe 或创建 shell。

各 hart 进入 `idle()` 后在自身内核栈上逐页归还启动栈，安装 `stvec`、配置定时器并开启中断，随后循环 `wfi()`。

## 虚拟地址空间布局（Sv39）

内核采用 Sv39（direct map 贪心使用 1 GiB / 2 MiB / 4 KiB 大页，用户态 `vm::u` 保持 4 KiB 页），恒等 direct map（`PAGE_OFFSET = 0`）；`vm::k::p2v()` / `v2p()` 仅限 direct-map 区间，不得用于用户地址、高位堆或内核栈。核心 Sv39 算法抽离在 [sv39.h](../src/kernel/mm/sv39.h)，其余细节见 [vm.h](../src/kernel/mm/vm.h)、[kalloc.h](../src/kernel/mm/kalloc.h) 与 [heap.h](../src/kernel/mm/heap.h)。

| Sv39 根项        | 范围与用途                                                                                                                                  |
| ---------------- | ------------------------------------------------------------------------------------------------------------------------------------------- |
| 0–127            | direct-map 窗口 `[0, 128 GiB)`：内核镜像（按段分权 W^X），以及减去镜像、启动栈、物理 0 页与 `no-map` 保留区后贪心大页映射的 RAM/保留区/MMIO |
| 128–255          | 进程私有用户虚拟空间 `[0x0000_0020_0000_0000, 0x0000_0040_0000_0000)`（128 GiB，`PTE_U=1`，4 KiB 页）                                       |
| 256–262          | 共享内核堆（`HEAP_BASE`）：7 个 1 GiB 小对象 arena，每大小类别一个，按页增长                                                                |
| 263–507、509–511 | 保留未用                                                                                                                                    |
| 508              | 共享线程内核栈窗口（`STACK_WINDOW_BASE`，1 GiB）：每线程独占全局唯一带 guard 页的栈槽                                                       |

**根页表冻结规则**：`vm::k::init()` 构建 direct map（根项 0–127，允许 1 GiB 叶表项）并为根项 256–262 与 508 预建共享 level-1 表后冻结所有共享内核根项。用户进程通过 `vm::create_process_pagetable()` 原样复制共享根项并独享 128–255；运行期堆与内核栈扩展仅写入共享子树下级页表，避免跨进程同步根项。`vm::k::translate()` 对冻结的 direct-map 根项（0–127）走无锁快路径，仅对高位动态子树加 `g_kernel_pt_lock`。

## 核心设计取舍

- **稠密 `cpuid` 与每 hart 队列**：硬件 `hartid` 仅用于固件交互；内核统一以存入 `tp` 的稠密 `cpuid` 索引各模块私有的 `PerHart<T>` 分片、锁所有者与启动栈池。调度队列（`ready` / `sleeping`）与 `idle` 按 hart 独立维护在 `sched` 内部的每 hart 调度器中，不跨 hart 迁移。
- **全局共享内核栈窗口且回收不撤映射**：所有线程栈位于根项 508 共享子树，使跨 hart、跨进程与中断上下文都能直接安全访问阻塞线程栈上的 `WaitQueue::waiter` 节点；栈槽回收仅挂回侵入式空闲链而不撤销页表映射，从而避免在尚无跨 hart TLB shootdown 时出现陈旧翻译。
- **跨特权级拷贝保持 `sstatus.SUM = 0`**：内核全程禁止直接解引用用户虚拟地址，`vm::copy_from_user()` / `copy_to_user()` 通过软件遍历目标进程页表并校验 `PTE_V | PTE_U` 及权限后经 direct-map 完成拷贝，防止非法用户指针触发内核态缺页。
- **串口 I/O 按调度语义正交拆分**：[console::Sink](../src/kernel/diag/console_sink.h) 负责不可调度的同步日志与无锁 panic 通道，[dev::CharDevice](../src/kernel/dev/char_device.h) 负责可睡眠的交互式读写（syscall）；驱动按需组合二者，避免日志或中断路径依赖调度器或引入锁环。
- **两阶段阻塞握手、可中断睡眠与切出后即时回收**：`sched::prepare_sleep()` 返回 move-only 的 `sched::SleepTicket` 并由 `sched::sleep(SleepTicket&&)` 显式消费（见 [schedule.h](../src/kernel/sched/schedule.h)），同步原语通过 `WaitQueue::wait()`（见 [wait_queue.h](../src/kernel/concurrency/wait_queue.h)）将 `sched::might_sleep()` 契约校验、加锁检查、`prepare_sleep()`、睡眠与 `finish_wait()` 收拢在单一作用域内；支持 `Uninterruptible`、`Killable` 与 `Interruptible` 三级睡眠语义，通过 Dekker store-load 配对避免并发唤醒/打断丢失；等待者醒来后须在 `WaitQueue::wait()` 内重新获取外部锁作为屏障，配合每 hart 调度器叶锁模型消除并发打断下的栈上节点与对象回收竞态；线程/进程退出时挂入调度器待回收槽，在切到目标线程栈后由 `sched::finish_switch()` 立即调用 `proc::reap_thread()` 回收内核栈槽、线程对象及最后一个线程对应的用户地址空间。
- **Plan 9 风格对称 VFS、词法 `..` 与分离式卸载**：[src/kernel/fs/](../src/kernel/fs/) 以 `Filesystem` 与 move-only RAII `OwnedFid` 为统一后端协议，区分不可变未打开路径游标 `Chan` 与带同步偏移游标的已打开会话 `OpenFile`，由 `Namespace` 按 `(Filesystem*, qid.path)` 维护挂载表（不持有 `cwd`，相对路径由调用方显式传入基准 `Chan`）；因设计上不包含符号链接与硬链接，`..` 一律基于 `Chan` 的规范绝对路径做词法归约（见 [path.h](../src/kernel/fs/path.h)）；`unmount()` 仅在目标挂载之下存在嵌套子挂载时返回 `BUSY`，否则采用 detach 语义摘除挂载项，已持有的 `Chan`/`OpenFile` 经引用计数继续有效；为适配内核堆上限（`heap::MAX_SIZE` ≤ 1024 字节），各 VFS 堆对象及 `MemFs` 内部节点与 512 字节 `mem_chunk` 链均通过 `static_assert` 约束在 `heap::MAX_SIZE`（1024 字节）以内。

## 跨模块不变量与锁序

| 不变量 / 规则                                                                 | 约束说明                                                                                                                                                                                                                                                                      |
| ----------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 高位堆与线程栈仅在 `vm::enable()` 后访问                                      | 分页启用前（含 `.init_array` 构造期）不得触发 `new` 或解引用堆对象                                                                                                                                                                                                            |
| boot 上下文切入 `idle()` 为单向交接                                           | `idle()` 会归还本 hart 启动栈页，旧 boot 上下文永不恢复                                                                                                                                                                                                                       |
| DTB、静态 `fdt::Tree` 与已探测驱动对象存活至内核结束                          | 设备名、属性 `string_view` 与子系统设备指针均借用其存储；DTB 自身已记入保留区以防物理池误分配                                                                                                                                                                                 |
| 外部中断控制器与 handler 注册早于 `g_started` 发布与中断开启                  | 运行期分发表只读，无并发注销或热插拔                                                                                                                                                                                                                                          |
| 正常输出锁序：`console → UART`（无唤醒）；交互写锁序：`Mutex → UART → 调度器` | 睡眠前必须释放 UART 自旋锁；`WaitQueue` 唤醒在外部原语/设备锁内直接执行（`Primitive/Device → 调度器`），等待者醒来后在外部锁内完成 `finish_wait()`                                                                                                                            |
| 块设备锁序：`VirtioBlk::m_lock → 调度器`                                      | DMA 缓冲区经 `vm::k::translate()`（持 `g_kernel_pt_lock`）逐页翻译必须发生在获取 `VirtioBlk::m_lock` 之前，禁止嵌套；持 `m_lock` 期间禁止调用常规 `LOG_*`；等待槽位与 DMA 完成一律采用 `SleepMode::Uninterruptible`                                                           |
| panic 路径完全绕过常规锁                                                      | 先关本地 `SIE` 并置 panic 闩锁屏蔽设备中断（常规日志丢弃），再经 `console::Sink::write_emergency()` 轮询输出                                                                                                                                                                  |
| 进程与调度锁序：`ProcessManager → Process → 调度器`                           | 每 hart 调度器锁为全内核严格叶锁（持锁期间禁止嵌套其他锁或调用常规 `LOG_*`）；`ProcessManager` 经弱链表与 `try_retain()` 防止并发遍历 UAF；`HandleTable` 锁为严格叶锁（不嵌套且不在锁内释放引用）；`HandleTable::clear()`、`Latch` 及页表/栈回收一律在释放 `Process` 锁后执行 |
| VFS 锁序：`Namespace::m_lock → OpenFile::m_lock → Filesystem`                 | 持 `Namespace::m_lock` 期间严禁调用任何 `Filesystem` 虚方法或释放 `Chan`、`Filesystem` 及挂载节点的最后一个 `RefPtr`（避免持锁重入 `clunk()` 等回调）；见 [lock.h](../src/kernel/fs/lock.h) 与 [namespace.h](../src/kernel/fs/namespace.h)                                    |
| 调度切换前提：关本地中断（`SIE = 0`）且不持任何自旋锁                         | 严禁持自旋锁调用 `sleep()`、`schedule()`、`yield()` 或 `exit_current()`；跨进程切页表由 C++ 调度层在 `switch_context()` 前完成                                                                                                                                                |
| 汇编偏移锁定                                                                  | 修改 `kernel_context`、`trap_frame`、`trap_scratch` 或 boot 栈布局须同步核对对应汇编与 `static_assert`                                                                                                                                                                        |

## 当前边界与非目标

以下为当前演进阶段的明确边界（非疏漏）：

- **硬件与中断**：仅面向 QEMU `virt`，boot hart 固定为硬件 hart 0；PLIC 固定使用 hart 0 的 S-mode context 1，不支持 `interrupts-extended`、多控制器或共享 IRQ 仲裁；VirtIO 仅实现现代 MMIO v2 与 `virtio-blk`（`DeviceID == 2`）原始块设备驱动，其余空槽或未支持 `DeviceID` 标记为 `Status::Absent`，尚无块缓存、分区表或持久化磁盘文件系统。
- **内存管理**：无跨 hart TLB shootdown、无按需分页、无栈溢出恢复；内核堆仅支持 ≤ 1024 字节且不归还数据页，物理页分配器（buddy）仅维护 `is_free` 位图，经 `phymem::UniquePage` / `PageBlock { addr, size }` 显式携带块大小并支持重复释放与对齐校验，无引用计数。
- **进程与调度**：支持多用户线程、基于 trap 边界的协同退出、`Uninterruptible` / `Killable` / `Interruptible` 睡眠与阻塞打断（覆盖 `WaitQueue`、`Mutex`、`Semaphore`、`Latch`、`Process::wait_*` 与 `dev::CharDevice`/`Ns16550`），以及基于每进程句柄表的最小控制台 I/O、进程/线程管理与关机系统调用（完整列表见 [syscall_table.h](../src/uapi/syscall_table.h)）；尚无 POSIX 信号、睡眠超时、统一流/文件句柄表、命令行 `argv` 传参、`fork`/`exec`、优先级、跨 hart 调度迁移或唤醒 IPI；上下文切换不保存/恢复浮点寄存器。
- **文件系统（VFS）**：已实现 9P 风格对称 VFS（`Filesystem`、`OwnedFid`、`Chan`、`OpenFile`、`Namespace`）与内存后端 `MemFs`，已通过宿主机 `test-host` 验证并编译链接进内核；尚未接入 `Process`/`HandleTable`/系统调用，亦未实现 union mount（当前仅支持 `MountFlags::Replace`）、设备/内核虚拟文件系统、持久化磁盘文件系统、符号链接/硬链接或路径权限鉴权。
- **设备与诊断**：平台表与驱动 arena 为固定容量，不支持设备卸载或热插拔；日志级别仅支持编译期过滤（`SEELE_LOG_LEVEL`），无运行期调整；默认构建 panic 后仅停住当前 hart（无内核转储或跨特权级用户栈回溯）。
