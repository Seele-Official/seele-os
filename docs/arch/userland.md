# 用户态与命令行

本文说明用户态启动链、进程职责划分、shell 与 toolbox 的跨进程契约及 rootfs 布局。内核 ELF 加载与 `spawn` 语义见 [proc-sched.md](proc-sched.md)，构建与磁盘打包流程见 [build.md](../build.md)。

## 启动链与监督

非测试构建中，[kernel_init](../../kernel/kmain.cc) 经 `proc::spawn_user_program()` 启动 `/sbin/init`，启动时机见 [architecture.md](../architecture.md)。

- **用户 ELF 来源**：内核镜像不内嵌用户 ELF，初始进程与后续 `spawn` 都从 rootfs 流式加载。
- **init 的 stdio**：存在交互字符设备时，`kernel_init` 调用 `proc::make_console_stdio_fds()`，成功则 init 继承控制台 stdio。
- **stdio 降级**：交互字符设备缺失或 stdio 创建失败时，init 以空 `FdTable` 启动，内核记录一条警告日志。

[user/init/main.cc](../../user/init/main.cc) 是 PID 1 监督进程：

- **监督循环**：init 拉起 `/bin/sh`、等待其结束并输出退出诊断，随后重新拉起。
- **故障隔离**：shell 退出或故障不会终止 init，串口会话不会因 shell 崩溃而永久丢失。
- **致命失败**：无法拉起 `/bin/sh` 时，init 向 stderr 报错并退出。

## 职责划分与 rootfs 布局

rootfs 路径是内核、init、shell 与 toolbox 之间的启动契约，打包清单以 [tools/disk.json](../../tools/disk.json) 为准。

| 路径            | 职责                     | 设计取舍                                     |
| --------------- | ------------------------ | -------------------------------------------- |
| `/sbin/init`    | PID 1，拉起并监督 shell  | 监督策略独立于命令执行                       |
| `/bin/sh`       | 命令解析、作业控制与交互 | 仅内置 `cd` 与 `exit`，其余命令交给外部程序  |
| `/bin/toolbox`  | BusyBox 风格多调用命令集 | 单 ELF 提供多个 applet，不逐个维护可执行文件 |
| `/tests/mtdemo` | 多线程演示               | 不进入 `/bin/` 与 toolbox applet 集合        |
| `/tests/spin`   | 可被 `kill` 的后台测试   | 不进入 `/bin/` 与 toolbox applet 集合        |

- **shell 内置命令**：`cd` 与 `exit` 修改 shell 自身状态，必须留在 shell 进程内。
- **工作目录继承**：子进程 `chdir` 不影响父 shell 的 `cwd`。
- **外部终止**：外部进程不能代替 shell 执行 `exit`，但可用 `kill` 终止 shell，随后由 `init` 重启。
- **内核挂载点**：`/dev` 与 `/tmp` 由内核在 `fs::init()` 中分别挂载 `DevFs` 与 `MemFs`，见 [fs.md](fs.md)。
- **源码布局**：各用户程序位于 `user/` 下独立源码目录，`user/crt/` 提供共享运行时。

## shell 与 toolbox 契约

- **显式路径**：shell 对包含 `/` 的命令名直接 `spawn`，例如 `/tests/mtdemo` 或 `/bin/toolbox ls`。
- **裸命令名**：裸命令名 `name` 映射为 `/bin/toolbox`，argv 为 `{"/bin/toolbox", name, args...}`。shell 只依赖这一约定，不维护 applet 名称表。
- **`toolbox` 入口**：裸 `toolbox` 直接以 `/bin/toolbox` 加后续参数启动，不插入 applet 名，因此 `toolbox <applet> [args...]` 与无参数帮助请求均可直接使用。
- **toolbox 分发**：[user/toolbox/main.cc](../../user/toolbox/main.cc) 支持 `toolbox <applet> [args...]` 与按 `argv[0]` 的 basename 选择 applet。
- **toolbox 失败语义**：无参数或帮助请求打印 applet 列表，未知 applet 报错并返回非零状态。
- **扩展方式**：新增 applet 只需修改 toolbox，无需改动 shell。
- **测试程序路径**：`/tests/mtdemo` 与 `/tests/spin` 不属于 toolbox applet，必须使用显式路径调用。
- **交互语法**：交互式 shell 支持参数、`> <file>` 输出重定向与末尾 `&` 后台执行。

applet 集合、交互细节、错误文案与退出码以源码和 `help` 输出为准，不在本文展开。
