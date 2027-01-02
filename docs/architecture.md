# 系统架构

本文是系统全局架构骨架，记录分层边界、启动交接、全局锁序、跨模块硬不变量与当前非目标。子系统跨模块设计见下方专题页，单模块接口与实现细节以源码注释为准。

## 子系统专题

| 专题                               | 涵盖内容                                               |
| ---------------------------------- | ------------------------------------------------------ |
| [内存与 Sv39](arch/mm.md)          | 地址空间布局、共享根项冻结、内核栈窗口与用户态拷贝     |
| [进程与调度](arch/proc-sched.md)   | 多 hart 调度、睡眠握手、退出清理、`FdTable` 与 `spawn` |
| [虚拟文件系统](arch/fs.md)         | Plan 9 对称 VFS、路径与卸载语义、流设备旁路与 VFS 锁序 |
| [用户态与命令行](arch/userland.md) | 用户态启动链、shell/toolbox 分工与 rootfs 布局         |

## 设计原则

- **S-mode + OpenSBI 引导**：QEMU 默认以 `-bios default` 加载 OpenSBI 完成 M-mode 初始化。内核直接从 S-mode 入口启动，并通过反射生成的 [SBI](../kernel/arch/sbi/sbi.h) 接口调用 HSM / IPI / TIME / SRST / DBCN / FWFT 服务。
- **强制启用硬件 A/D 更新**：每个 hart 在启用 Sv39 前必须通过 SBI v3.0 FWFT 开启 `menvcfg.ADUE`（`PteAdHwUpdating`）。不支持或失败时直接 panic，内核不预填 PTE 的 A/D 位。
- **freestanding 运行时**：不链接宿主运行时，仅使用工具链 freestanding 头文件与仓库自带运行时符号，编译约束与归属见 [build.md](build.md)。
- **启动期建拓扑，运行期动态扩展**：内存区域、设备、平台表与系统进程在启动期建立。运行期支持内核堆按需增长，以及用户进程和线程的创建与即时回收。
- **固定容量与显式失败**：平台表容量由 [cmake/KernelConfig.cmake](../cmake/KernelConfig.cmake) 定义，超限处理按表区分：
    - `usable`、设备与 hart 等发现表超限时告警并截断。
    - 保留内存表超限时先原地归并压缩，仍超限或地址回绕则 panic。
    - 关键资源耗尽时 panic。

## 模块分层与依赖边界

```text
kernel/boot/start.S → start.cc        S-mode 入口：选栈、cpuid、S-mode CSR 初始化
                │
                ▼
kernel/kmain.cc                       S-mode 启动编排
  ├─ platform                         早期 console、内存/hart/设备发现、MMIO
  ├─ mm                               物理页 → Sv39 页表 → 堆与线程栈
  ├─ dev                              活动设备绑定（char/power/block）
  ├─ drivers                          控制器与外设 probe、串口、关机与 VirtIO 块设备
  ├─ arch                             RISC-V CSR、hart 标识、SBI 封装、定时器（Sstc / SBI TIME）与 trap 入口
  ├─ proc + sched + concurrency       进程/线程、ELF64、FdTable、调度与同步原语
  ├─ fs                               根命名空间装配与内核互斥锁后端
  ├─ syscall                          U-mode 系统调用分发、uaccess 边界与 proc/io/fs/misc 处理
  ├─ diag                             同步日志、紧急输出、panic 与帧指针回溯
  └─ cxx                              内核 C++ 运行时、operator new/delete、abort() 与 UBSan 桩

libs/fs                               Plan 9 风格对称 VFS（MemFs、DevFs 与 FatFs）
libs/gpt                              只读 GPT 分区表与 UEFI GUID 解析
libs/fdt                              只读 DTB v17 与 RISC-V 绑定解析
libs/io                               纯设备接口（io::BlockDevice、io::CharDevice）
libs/uapi                             内核与用户态共享的系统调用 ABI 表
libs/libc + libs/util                 共享 freestanding C 字符串库与工具原语
user/init                             PID 1：拉起并监督 /bin/sh
user/sh                               交互式 shell：解析、重定向与作业控制
user/toolbox                          BusyBox 风格多调用命令集
user/tests                            /tests 下的演示与测试程序
user/crt                              用户态启动与系统调用运行时
```

| 边界               | 约定                                                     | 权威入口                                                                                                        |
| ------------------ | -------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------- |
| FDT → 平台 → 驱动  | `libs/fdt/` 与 `platform/` 位于 `drivers/` 之下          | [fdt.h](../libs/fdt/fdt.h)、[device.h](../kernel/platform/device.h)、[registry.h](../kernel/drivers/registry.h) |
| 平台 → VM / MMIO   | `vm::k::init()` 统一建图，`mmio::map()` 只借用别名       | [vm.h](../kernel/mm/vm.h)、[mmio.h](../kernel/platform/mmio.h)                                                  |
| 控制器/设备 → trap | 经 `ExternalController` / `ExternalHandler` 解耦硬件     | [trap.h](../kernel/arch/trap.h)、[plic.cc](../kernel/drivers/irq/plic.cc)                                       |
| 驱动 → 设备抽象    | 经无 RTTI 的 `Implements` / `interface_cast` 暴露接口    | [interface.h](../libs/util/interface.h)、[char_device.h](../libs/io/char_device.h)                              |
| 内核 ↔ 用户态      | 反射生成的 syscall 分发表、0 基 `FdTable` 与 SysV 初始栈 | [proc-sched.md](arch/proc-sched.md)、[syscall_table.h](../libs/uapi/syscall_table.h)                            |
| VFS ↔ 文件系统实现 | 上层仅经 9P 风格 `Filesystem` 与 `OwnedFid` 访问后端     | [fs.md](arch/fs.md)、[filesystem.h](../libs/fs/filesystem.h)                                                    |

- **驱动不直接解析 FDT**：驱动不包含 `fdt.h`，只经 `platform/` 的设备描述获取硬件信息。
- **设备接口落点**：驱动暴露的设备接口包括 [console_sink.h](../kernel/diag/console_sink.h)、[char_device.h](../libs/io/char_device.h)、[power.h](../kernel/dev/power.h) 与 [block_device.h](../libs/io/block_device.h)。

## 设备与 I/O 设计取舍

- **串口 I/O 按调度语义正交拆分**：[console::Sink](../kernel/diag/console_sink.h) 负责不可调度的同步日志与无锁 panic 通道，[io::CharDevice](../libs/io/char_device.h) 负责可睡眠的交互读写。两者分离避免日志或中断路径依赖调度器或引入锁环。
- **驱动对象静态生命周期**：已探测驱动对象存活至内核结束，从驱动私有 arena（`drivers::alloc_private<T>()`）分配而非占用内核堆。
- **probe 失败回滚**：probe 返回失败或设备缺失时，自动回滚该次 arena 分配。

## 启动与交接顺序

启动编排入口为 [kmain.cc](../kernel/kmain.cc)。分页与堆的前置顺序固定，启动上下文到线程上下文的交接为单向过程。

### boot hart（任意硬件 `boot_hartid`，`cpuid = 0`）

1. **S-mode 入口**：[start.S](../kernel/boot/start.S) 选定 boot 栈并置 `tp = 0`，[start.cc](../kernel/boot/start.cc) 初始化 S-mode CSR。完成后具备可用栈且物理内存可直访，全局 C++ 对象尚未构造。
2. **早期初始化**：清 `.bss` 并执行 `cxx::init()`，经 `platform::early::init()` 挂接 SBI DBCN 早期控制台与 SBI SRST 兜底关机，并完成本 hart 的 `hart::init()` 与 `trap::init_hart()`（屏蔽 `sie`、清 `sscratch` 并安装 `stvec`）。完成后早期控制台、兜底关机与同步异常接管就绪。
3. **平台发现与定时器**：由 `platform::init()` 解析 DTB 并填充拓扑与设备表，再由 `timer::init()` 选定计时后端并记录时钟频率。完成后 DTB、内存表、设备表与定时器配置就绪。
4. **内存与分页**：依次执行 `phymem::init()`、`vm::k::init()`，通过 SBI FWFT 开启 `menvcfg.ADUE`，再执行 `vm::enable(vm::k::pagetable())`。完成后物理页可分配，共享根项冻结，高位堆与栈窗口可用。
5. **内核对象与驱动**：`proc::init()` 建立 `PID 0`，`drivers::probe_all()` 按 `Core → Device → Late` 探测外设。完成后外部中断、正式串口与关机设备就绪。
6. **初始线程与发布**：入队 `kernel_init`，经 SBI HSM `hart_start` 拉起其余 hart。各 hart 经 `sched::start_hart()` 创建并绑定自身 `idle` 后切入。

`kernel_init` 在线程上下文中执行 `fs::init()`。测试构建随后运行 `ktest`，非测试构建无条件启动 `/sbin/init`。

### secondary hart（`cpuid = 1, 2, ...`）

1. **拉起**：boot hart 在共享状态就绪后经 SBI HSM `hart_start` 拉起 secondary。
2. **入口**：`_secondary_entry` 从 `opaque` 参数获取 `cpuid`，启动栈也由 `cpuid` 推导。
3. **分页**：通过 SBI FWFT 开启本 hart 的 `menvcfg.ADUE`，并启用共享内核根表。
4. **切入调度**：`sched::start_hart()` 创建并绑定本 hart 的 `idle`，然后切入。测试构建会在此前额外入队 `ktest` 工作线程。

secondary 不重复平台发现、驱动 probe 或启动 `/sbin/init`。

### 进入 idle

各 hart 进入 `idle()` 后在自身内核栈上逐页归还启动栈，配置首个定时器并开启中断，随后循环 `wfi()`。

## 全局锁序与跨模块不变量

### 全局锁序

- **常规日志**：锁序为 `console → UART`，且不触发唤醒。
- **panic 输出**：panic 路径先关本地 `SIE` 并置闩锁屏蔽设备中断，再经 `console::Sink::write_emergency()` 无锁轮询输出。
- **交互字符设备**：锁序为 `Mutex → UART → 调度器`，睡眠前必须释放 UART 自旋锁。
- **块设备**：锁序为 `VirtioBlk::m_lock → 调度器`，持锁期间禁止常规 `LOG_*`。
- **DMA 翻译先于设备锁**：DMA 缓冲区逐页翻译可能获取 `g_kernel_pt_lock`，必须在获取 `VirtioBlk::m_lock` 等设备自旋锁之前完成。
- **通用 `WaitQueue` 唤醒**：唤醒在外部原语或设备锁内直接执行（`Primitive/Device → 调度器`），等待者醒来后在外部锁内完成 `finish_wait()`。
- **进程与调度**：锁序为 `ProcessManager → Process → 调度器`，细则见 [proc-sched.md](arch/proc-sched.md)。
- **VFS**：锁序为 `Namespace::m_lock → OpenFile::m_lock → Filesystem`，细则见 [fs.md](arch/fs.md)。

### 跨模块硬不变量

- 分页启用（`vm::enable()`）前，包括 `.init_array` 构造期，不得触发 `new` 或解引用高位堆与线程栈对象。
- boot 上下文切入 `idle()` 是单向交接，启动栈页被归还后永不恢复。
- DTB、静态 `fdt::Tree` 与已探测驱动对象存活至内核结束，上层借用的指针与 `string_view` 依赖该生命周期。
- 外部中断控制器与 handler 注册早于 SBI HSM 拉起 secondary hart 与中断开启，运行期分发表只读。
- 调度切换前提是本地关中断（`SIE = 0`）且不持任何自旋锁。
- 修改 `kernel_context`、`trap_frame`、`trap_scratch` 或 boot 栈布局时，必须同步核对汇编偏移与 `static_assert`。

## 当前非目标与限制

以下仅列出当前演进阶段明确不支持或尚未实现的能力：

- **硬件平台**：仅面向 QEMU `virt`。
- **中断控制器**：PLIC 仅支持单控制器且只绑定 boot hart 的单个 S-mode context，不支持多控制器或共享 IRQ 仲裁。
- **块设备**：VirtIO 仅实现现代 MMIO v2 的 `virtio-blk` 读写，尚无块缓存。
- **驱动框架**：不支持设备卸载或热插拔。
- **内存管理**：无跨 hart TLB shootdown、按需分页或栈溢出恢复。内核堆不归还数据页，物理页分配器无引用计数。
- **进程与调度**：尚无 POSIX 信号、睡眠超时、管道或 Socket、`fork`/`exec`、优先级、跨 hart 迁移或浮点寄存器上下文保存。
- **进程权限**：尚无进程权限隔离或 PID 1 保护。
- **文件系统**：尚无 union mount、内核状态虚拟文件系统、符号链接、硬链接或路径权限鉴权。
- **日志**：日志级别仅支持编译期过滤（`SEELE_LOG_LEVEL`），无运行期调整。
- **panic 诊断**：默认构建 panic 后仅停住当前 hart，无内核转储或跨特权级用户栈回溯。
