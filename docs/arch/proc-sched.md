# 进程、调度与用户态边界

本文记录多 hart 调度、两阶段睡眠握手、进程生命周期与退出清理、统一 `FdTable` 及 `spawn` 与系统调用边界。接口契约见 [schedule.h](../../kernel/sched/schedule.h)、[wait_queue.h](../../kernel/concurrency/wait_queue.h)、[process.h](../../kernel/proc/process.h)、[fd_table.h](../../kernel/proc/fd_table.h)、[elf_loader.h](../../kernel/proc/elf_loader.h)、[exec.h](../../kernel/proc/exec.h)、[dispatch.h](../../kernel/syscall/dispatch.h) 与 [syscall_table.h](../../libs/uapi/syscall_table.h)。

## 多 hart 调度与阻塞握手

- **稠密 `cpuid` 与每 hart 独立队列**：硬件 `hartid` 仅用于固件交互，内核统一用存入 `tp` 的稠密 `cpuid` 索引 `PerHart<T>` 分片、锁所有者与启动栈。每个 hart 维护独立的调度器与 `idle`，线程不跨 hart 迁移。
- **两阶段阻塞握手**：`sched::prepare_sleep()` 返回 move-only 的 `sched::SleepTicket`，须由 `sched::sleep()` 显式消费。`WaitQueue::wait()` 将 `sched::might_sleep()` 校验、加锁检查、`prepare_sleep()`、睡眠与 `finish_wait()` 收拢在单一作用域内。
- **三级睡眠与无丢失唤醒**：调度层支持 `Uninterruptible`、`Killable` 与 `Interruptible` 睡眠，通过 Dekker store-load 配对避免并发唤醒或打断丢失。等待者醒来后须在 `WaitQueue::wait()` 内重新获取外部锁作为屏障，消除并发打断下的栈上节点与对象回收竞态。
- **调度器叶锁**：每 hart 调度器锁是全内核严格叶锁。持锁期间禁止嵌套其他锁或调用常规 `LOG_*`。
- **调度切换前提**：`sleep()`、`schedule()`、`yield()` 与 `exit_current()` 均要求本地关中断（`SIE = 0`）且不持任何自旋锁。跨进程切换页表由 C++ 调度层在 `switch_context()` 前完成。
- **跨核唤醒 IPI**：当 `HartScheduler` 将远端处于 `idle` 的 hart 上阻塞线程移入就绪队列时，在释放调度器锁后经 `hart::send_ipi()` 发送 S-mode 软件中断（`SSIP`）。目标核在 `kerneltrap` 处理 `SOFT_INT` 时清除 `SSIP` 并调用 `sched::schedule()`，在 `usertrap` 中仅清除 `SSIP` 而不抢占用户态线程。

## 进程生命周期与退出清理

- **系统进程与用户进程**：`PID 0` 是借用共享内核页表的系统进程。用户进程（`PID >= 1`）拥有私有用户地址空间、独立堆分配的 `FdTable`，以及 VFS `Namespace` 与 `cwd` 引用。
- **VFS 上下文继承**：`sys_spawn()` 将父进程的 VFS `Namespace` 与 `cwd` 传给子进程。
- **开中断同步退出清理**：所有用户线程退出路径必须在关中断调用 `sched::exit_current()` 之前，于开中断线程上下文执行 `Process::retire_current_thread()`。当最后一个活跃线程退出（或 0 线程 `terminate()`）时，在锁外同步清空 `FdTable` 并释放 `cwd` 与 `Namespace`。
- **关中断回收边界**：上述同步清理保证已启动进程随后在关中断或 `idle` 上下文执行的 `reap_thread()` 与 `on_zero_refs()` 永不触发可睡眠的 `FsMutex::lock()`。
- **切出后即时回收**：线程退出时挂入调度器待回收槽。切换到目标线程栈后，由 `sched::finish_switch()` 立即调用 `proc::reap_thread()` 回收内核栈槽、线程对象与最后一个线程对应的用户地址空间。
- **强表生命周期与 `Exited` 摘表**：`Process::create()` 创建未注册的 `Created` 进程，`Process::start()` 在 `ProcessManager → Process → 调度器` 锁序下原子切入 `Alive`、入队主线程并由 `ProcessManager` 持有强引用。`reap_thread()` 在进程进入 `Exited` 时摘表并在锁外释放该强引用，随后 `on_zero_refs()` 断言已启动进程处于 `Exited`。
- **未启动进程自动回收**：未调用 `start()` 的 `Created` 进程尚未入表且无线程，在开中断、无自旋锁上下文释放最后一份 `ProcessHandle` 时由 `on_zero_refs()` 直接回收地址空间、fd 与 VFS 引用。

## 用户态边界、FdTable 与 spawn

- **反射生成系统调用分发**：`trap::usertrap()` 经 [dispatch.h](../../kernel/syscall/dispatch.h) 分发系统调用。分发表与用户态桩由 C++26 反射遍历 `uapi::abi` 注解声明自动生成，系统调用列表见 [syscall_table.h](../../libs/uapi/syscall_table.h)。
- **统一 0 基 `FdTable`**：每进程 `FdTable` 统一容纳 `fs::OpenFile` 与 `ProcessHandle`，`dup` 与 `dup2` 对两类对象通用。`FdTable` 锁为严格叶锁，绝不在锁内嵌套其他锁或释放对象引用。
- **创建前配置与两段式/一步式启动**：`Process::create()` 与 [exec.h](../../kernel/proc/exec.h) 的 `proc::create_user_program()` 在创建时直接接收调用方预构建（或默认）的 `FdTable` 与 `proc::vfs_context`，返回未启动的 `Created` 进程，中途丢弃 `ProcessHandle` 时由 `Process::on_zero_refs()` 自动回收。一步加载并启动的调用方使用 `proc::spawn_user_program()`，其在 `create_user_program()` 之上完成初始用户栈设置并调用 `Process::start()`。
- **`spawn` 资源准备与原子发布**：`sys_spawn()` 校验 `uapi::spawn_opts` 并单页暂存 `argv`，先经 `FdTable::clone()` 构建子进程 `FdTable`，再依次调用 `create_user_program()` 与 `setup_initial_stack()`。完成父进程 fd 插入与 `pid_out` 写回后调用 `Process::start()` 原子入表并启动主线程。
- **`fd_map` 叠加语义**：子进程先继承父进程 fd `0/1/2`，再按 `fd_map` 覆写或关闭指定描述符。
- **初始用户栈布局**：`setup_initial_stack()` 按 RISC-V SysV 约定在已映射用户栈顶写入 `argc`/`argv` 与 NUL 结尾字符串，由 [start.S](../../user/crt/start.S) 读取并转入 `__user_start(argc, argv)`。未调用 `setup_initial_stack()` 时，可直接传入 `INITIAL_USER_SP` 使用空参数帧 `argc = 0`。
- **VFS 流式加载与初始 shell**：用户 ELF64 由 [elf_loader.h](../../kernel/proc/elf_loader.h) 直接从 `fs::OpenFile` 按 `PT_LOAD` 段流式校验并读入用户物理页。`kernel_init` 通过 `proc::make_console_stdio_fds()` 与 `proc::spawn_user_program("/bin/shell", ...)` 启动初始用户进程。

## 锁序

- 全局层级为 `ProcessManager → Process → 调度器`，其中 `调度器` 与 `FdTable` 锁均为严格叶锁。
- `FdTable::clear()`、VFS 引用释放、`Latch` 以及页表和栈槽回收一律在释放 `Process` 锁后执行。
