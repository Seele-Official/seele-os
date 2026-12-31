# seele-os

基于 RISC-V 64 位架构的实验操作系统内核，旨在探索现代 C++26 在内核开发中的应用。

> [!IMPORTANT]
> 项目仍处于基础机制演进阶段，尚未形成稳定接口或 ABI。

## 快速开始

### 准备环境

- Linux x86-64 (glibc ≥ 2.28)
- [Pixi](https://github.com/prefix-dev/pixi/) (>=0.84)

在项目根目录运行：

```bash
pixi install --all  # 安装全部 Pixi 环境（default / host / tools）
pixi run qemu       # 构建内核与镜像并启动 QEMU
```

串口输出启动日志后会出现：

```text
seele-os sh: type 'help' for toolbox applets (builtins: cd, exit)
seele>
```

提示符为 `seele> `。可直接输入命令，例如：

```text
seele> help
seele> ls /
seele> /tests/mtdemo
seele> poweroff
```

命令、toolbox 与测试程序说明见 [用户态与命令行](docs/arch/userland.md)，更多运行与测试说明见 [构建、测试与调试](docs/build.md)。

## 文档导航

首次阅读建议按“构建 → 架构 → 开发约定”的顺序，各模块实现细节以源码及其注释为准。

| 文档                                    | 涵盖内容                                                       |
| --------------------------------------- | -------------------------------------------------------------- |
| [构建、测试与调试](docs/build.md)       | 环境准备、Debug 构建、测试套件、freestanding ABI 验证与符号化  |
| [系统架构](docs/architecture.md)        | 模块分层、启动顺序、全局锁序、非目标与 `docs/arch/` 子系统专题 |
| [用户态与命令行](docs/arch/userland.md) | 用户态启动链、shell/toolbox 分工与 rootfs 布局                 |
| [开发约定](docs/conventions.md)         | 命名、修饰符、所有权、错误处理、注释与提交检查                 |
