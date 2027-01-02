# 构建、测试与调试

本文说明环境准备、构建与测试工作流、freestanding ABI 验证以及故障诊断实操。

## 环境与工具链

- **平台要求**：Linux x86-64（宿主机 glibc ≥ 2.28），Pixi 版本要求见 [pixi.toml](../pixi.toml)。
- **三套正交环境**：[pixi.toml](../pixi.toml) 定义 `default`（RV64GC 交叉编译）、`host`（宿主机 C++ 单测）与 `tools`（Node/TS 工具、N-API、QEMU 与格式化）。
- **统一入口**：所有依赖均由 Pixi 管理，构建、测试、格式化与交叉工具始终通过 `pixi run` 调用，不直接调用宿主机二进制。

```bash
pixi install --all   # 一次性安装 default / host / tools
```

仅需 OS 交叉编译时可只运行 `pixi install`。

### 更新交叉工具链

远程工具链 channel 发布新版本时，先同步更新 [pixi.toml](../pixi.toml) 中 `riscv64-unknown-elf-gcc` 与 `riscv64-unknown-elf-libstdcxx` 的精确版本约束，再刷新对应包并核对 `pixi.lock`：

```bash
pixi update riscv64-unknown-elf-gcc riscv64-unknown-elf-libstdcxx
pixi install
```

## 构建、运行与测试

### 常用任务

```bash
pixi run build                                     # 配置并构建 build/qemu-virt/kernel.elf（Release）
pixi run build-user                                # 仅构建用户态 stripped ELF（user_bins）
pixi run qemu                                      # 构建并启动 QEMU（1 hart，build/qemu-virt/）
pixi run qemu 4                                    # 4 hart 启动
pixi run qemu 1 build/custom qemu-virt-debug       # 指定构建目录与 preset
pixi run disk                                      # 构建 user_bins 并生成 disk.img 与 scratch.img
pixi run pack-disk                                 # 跳过 OS 构建，直接从已有 ELF 打包镜像
pixi run test                                      # 汇总执行 test-host、test-tools 与 test-kernel
pixi run test-host                                 # 宿主机 GoogleTest + ASan/UBSan（build/host-tests/）
pixi run test-host 'FdtTest.*'                     # 透传 --gtest_filter
pixi run tsc                                       # TypeScript 类型检查（tools/tsconfig.json）
pixi run build-napi                                # 构建 Node-API 文件系统扩展（build/fs-napi/）
pixi run test-tools                                # Node.js 工具链单测（tools/test/*.test.ts）
pixi run test-kernel                               # 4 hart QEMU 内核自检 KTest（build/qemu-virt-test/）
pixi run test-kernel 1 mm                          # 1 hart 仅运行 mm 套件
pixi run test-kernel 4 'mm.*,buddy.*,-*death*'     # 支持 glob、逗号多选、@tag 与排除过滤
pixi run test-kernel 4 all build/qemu-virt-test '--verbose --fail-fast' # 第 4 参数透传 CLI 选项
pixi run test-kernel-list                          # 列出所有已注册 KTest 套件与用例
pixi run test-kernel-list '@smp'                   # 按过滤表达式列出匹配的 KTest 用例
pixi run test-kernel-release                       # 4 hart Release（-O2）内核自检 KTest
pixi run clean [buildDir]                          # 递归删除构建目录（默认 build）
```

### 构建目录与参数

- **构建根目录**：所有构建产物统一落在 `build/` 下。
- **三个 CMake 工程**：内核、宿主单测与 N-API 扩展分别由 [CMakePresets.json](../CMakePresets.json)、[tests/CMakePresets.json](../tests/CMakePresets.json) 与 [tools/fs_napi/CMakePresets.json](../tools/fs_napi/CMakePresets.json) 管理。
- **任务参数**：`configure`、`build`、`build-user` 与 `disk` 接受 `[buildDir] [preset]`，默认为 `build/qemu-virt` 与 `qemu-virt`。
- **配置缓存**：`configure` 在已存在 `CMakeCache.txt` 时跳过重配，对已配置目录传入不同 preset 会被静默忽略。修改缓存变量须换用新目录或显式调用 `pixi run cmake`。

### 磁盘镜像

- **`disk.img`**：由 [tools/disk.json](../tools/disk.json) 生成的 64 MiB GPT + FAT32 rootfs 镜像，目录布局见 [userland.md](arch/userland.md)。
- **`scratch.img`**：1 MiB 原始测试盘，LBA 0 带标记。
- **挂载关系**：`qemu` 仅挂载 `disk.img`（`blk0`），`test-kernel` 额外挂载 `scratch.img`（`blk1`）并启用 QEMU `snapshot=on` 写时复制，避免测试原地写脏镜像。
- **覆盖副作用**：`disk`、`pack-disk` 与 `qemu` 会重写 `<buildDir>/disk.img` 与 `<buildDir>/scratch.img`。
- **增量打包缓存**：`test-kernel*` 通过 `pack-disk-if-changed` 校验 `<buildDir>/.disk.stamp`，覆盖磁盘清单、输入文件与目录、核心打包脚本及 `build/fs-napi/seele_fs_napi.node`，仅在缓存失效时重建镜像。

### QEMU 运行与退出

- **启动参数**：[tools/lib/qemu.ts](../tools/lib/qemu.ts) 以 `virt`、128 MiB RAM、`-bios default` 与 `-serial stdio -monitor none` 启动 QEMU。
- **环境变量覆盖**：`SEELE_BIOS` 覆盖固件，`SEELE_QEMU` 覆盖 QEMU 可执行文件。
- **正常关机**：在 shell 中执行 `poweroff`。
- **内核卡死**：在另一终端确认本次 `qemu-system-riscv64` 的 PID 后执行 `kill -TERM <PID>`。

### Debug 构建与参数覆写

默认 preset 为 Release，所有配置均带 `-g`，`SEELE_ASSERT` 在所有构建中均启用。各 preset 差异如下：

- **Release（`qemu-virt`）**：`-O2 -DNDEBUG`，日志默认编译阈值为 `INFO`，`SEELE_UBSAN=OFF`。
- **Debug（`qemu-virt-debug`）**：开启 `_GLIBCXX_ASSERTIONS` 与 freestanding UBSan（`SEELE_UBSAN=ON`），日志默认编译阈值为 `DEBUG`。

```bash
pixi run build build/qemu-virt-debug qemu-virt-debug
pixi run qemu 1 build/qemu-virt-debug qemu-virt-debug
```

内核容量、栈尺寸与日志编译过滤级别（`SEELE_LOG_LEVEL`）等 `SEELE_*` 参数由 [cmake/KernelConfig.cmake](../cmake/KernelConfig.cmake) 定义、校验，并经 `-D` 同步注入 C++ 与汇编，头文件不设回退默认值。覆写参数时建议使用独立目录，避免污染默认构建：

```bash
pixi run cmake --preset qemu-virt -B build/custom -DSEELE_MAX_HARTS=8 -DSEELE_BOOT_STACK_SIZE=32768 -DSEELE_LOG_LEVEL=DEBUG
pixi run build build/custom
```

### 三套测试的定位

- **宿主机单测（`test-host`）**：运行在 `host` 环境，仅测试 [libs/](../libs/) 下的共享库代码，不引入 `kernel/` 头文件。
    - 使用 `gxx_linux-64`（GCC 16），无 Node.js 依赖。
    - 以 `host-tests` preset 构建至 `build/host-tests/`，开启 `-freflection`、GoogleTest 与 `-fsanitize=address,undefined -fno-sanitize-recover=all`。
    - 定义 `SEELE_HOST=1` 后，[assert.h](../libs/util/assert.h) 将断言失败输出到 `stderr` 并调用 `std::abort()`，以支持 `EXPECT_DEATH`。
    - `libs/fs/` 默认注入 `fs_mutex_host`（[mutex_backend.h](../libs/fs/host/fs/mutex_backend.h)），将 `FsMutex` 切换为 `std::mutex`。
- **TS 工具单测（`test-tools`）**：运行在 `tools` 环境，执行 `node --test tools/test/*.test.ts`。
    - 运行前先以 `fs-napi` preset 构建 `build/fs-napi/seele_fs_napi.node`。
    - 该插件以 `-O2` 构建且不开启 ASan/UBSan，以便未插桩的 `node` 直接 `dlopen`。共享文件系统实现已由 `test-host` 在 ASan/UBSan 下覆盖。
    - 插件只链接 `fs` 及其 `io`/`uapi`/`util` 等依赖，不引入内核代码。
- **内核态自检（`test-kernel` / `test-kernel-release`）**：编译并在 QEMU 中运行 [kernel/test/](../kernel/test/) 下经 C++26 反射注册的 `KTEST_SUITE` 套件（内核无关核心位于 [libs/ktest/](../libs/ktest/)，由 `test-host` 覆盖单测）。
    - Debug 自检使用 `qemu-virt-test` preset（Debug + `SEELE_TESTS=ON` + `SEELE_UBSAN=ON`，目录 `build/qemu-virt-test/`），Release 自检使用 `qemu-virt-test-release` preset（`-O2` + `SEELE_TESTS=ON`，目录 `build/qemu-virt-test-release/`）。
    - 支持通过 `KTEST_EXPECT_PANIC` / `KTEST_ASSERT_PANIC` 捕获预期 panic（[expect_panic.h](../kernel/test/expect_panic.h)），并在每个用例后自动校验锁深度、中断状态以及物理页/堆/内核栈/进程/线程泄漏。
    - 经 `/chosen/bootargs` 传入 `test=<expr>`（支持 glob、逗号多选、`@tag`/`@smp`/`@single` 与 `-` 排除）、`test_list=1`、`test_verbose=1` 与 `test_fail_fast=1`。
    - 测试期默认将运行期内核日志阈值提升至 `WARN` 并折叠 OpenSBI 横幅（失败或超时时自动回放完整启动日志，传 `--verbose` 可直出原始串口流）。
    - 运行完毕由 `sifive_test` 返回退出码 `0`/`1`，超时退出码为 `124`。
    - [tools/cli.ts](../tools/cli.ts) 维护总超时看门狗（默认 60 s）、单用例墙钟看门狗及静默看门狗（均默认 15 s），并在解析 `[ RUN  ] <suite>.<name> (timeout=<N> ms)` 时按 `ktest::timeout_ms` 同步调整单用例墙钟与静默上限。
    - `test-kernel` 与 `test-kernel-release` 接受第 4 个可选参数 `extraArgs`，用于向 [tools/cli.ts](../tools/cli.ts) 透传 `--verbose`、`--fail-fast`、`--timeout` 与 `--case-timeout` 等选项。

## Freestanding ABI 与构建流水线

- **编译硬约束**：内核与用户程序共享 [CMakeLists.txt](../CMakeLists.txt) 中的 `freestanding_options`，即 `-freflection -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit`。
- **语言标准与链接选项**：C++26 由 [SeeleCommon.cmake](../cmake/SeeleCommon.cmake) 设置，`-nostdlib -nostartfiles -static` 由各可执行目标单独添加。
- **运行时缺失项**：不提供 `std::terminate`、`atexit`/`__cxa_atexit`、`malloc`/`free`、libgcc 或 libatomic。
- **编译期反射**：工具链 freestanding 头文件额外提供仅限编译期（`consteval`）使用的 `<meta>` 反射支持。
- **静态对象**：局部静态对象须在单线程期首次构造，避免带非平凡析构的静态对象。
- **原子宽度**：`std::atomic` 限于目标原生 lock-free 宽度。
- **C 字符串头文件**：C 字符串接口使用仓库自带 `<string.h>` 而非 `<cstring>`。

### 运行时归属

- **共享 C 字符串库**：[libs/libc/](../libs/libc/) 以 `-fno-builtin` 提供单目标静态库 `libc`，内核与用户态 `user_crt` 共用。
- **内核 C++ 运行时**：[kernel/cxx/](../kernel/cxx/) 提供 `new.cc`、`runtime.cc`、`abort.cc` 与 freestanding UBSan 桩 `ubsan.cc`，后者仅在 `SEELE_UBSAN=ON` 时编译。
- **内核失败路径**：`abort()`、UBSan 命中与抛异常形式的分配失败统一转入 `panic`，nothrow 形式的分配在内存耗尽时返回 `nullptr`。
- **用户态 ELF**：[user/CMakeLists.txt](../user/CMakeLists.txt) 编译保留 `-g` 的独立 ELF，并用 `objcopy --strip-all` 生成裁剪镜像（目标 `user_bins`，标记 `ALL`）。
- **磁盘打包**：[tools/disk.json](../tools/disk.json) 将 `user_bins` 产物打包进 `disk.img`。

### 新增运行时依赖验证流程

改动 `libs/libc/`、`kernel/cxx/`、`user/crt/`，或引入新的标准库头文件、宽整数、原子操作时：

1. 在实际路径中覆盖正常与失败分支。新增链接段须核对 [kernel/linker.ld](../kernel/linker.ld) 的保留规则。
2. 构建 Release 与 Debug，确认最终 ELF 均无未定义符号，以下 `nm -u` 均应无输出：

    ```bash
    pixi run build
    pixi run riscv64-unknown-elf-nm -u build/qemu-virt/kernel.elf build/qemu-virt/user/*.elf
    pixi run build build/qemu-virt-debug qemu-virt-debug
    pixi run riscv64-unknown-elf-nm -u build/qemu-virt-debug/kernel.elf build/qemu-virt-debug/user/*.elf
    ```

3. 在 QEMU 中实际运行并覆盖相关路径。

## 调试与诊断实操

断言宏见 [assert.h](../libs/util/assert.h)，panic 语义见 [panic.h](../kernel/diag/panic.h)，日志与格式串检查见 [console.h](../kernel/diag/console.h) 与 [format.h](../libs/util/format.h)，帧指针栈回溯见 [stacktrace.cc](../kernel/diag/stacktrace.cc)。

### 地址符号化

使用与本次运行严格一致的 `kernel.elf` 或用户 ELF（如 `user/sh.elf`）：

```bash
pixi run riscv64-unknown-elf-addr2line -f -C -i -e build/qemu-virt/kernel.elf 0x8020019a
```

- **参数含义**：`-f` 输出函数名，`-C` 还原 C++ 符号，`-i` 展开内联帧。
- **返回地址偏移**：栈回溯打印的是返回地址。因存在 2 字节 RVC 压缩指令，定位精确调用点时需结合 `riscv64-unknown-elf-objdump -d` 反汇编。

### 排查要点

- **完全无输出**：检查 QEMU 串口参数、`platform::early::init()` 与驱动 `console::attach()` 挂接状态。
- **仅见 `abort() called`**：多为 Debug 下 `_GLIBCXX_ASSERTIONS` 触发（如空 `optional`/`expected`），从回溯 `#0` 向上定位调用点。
- **栈回溯提前截断**：回溯仅覆盖当前线程栈或建线程前的本 hart 启动栈，超出该栈范围、`ra == 0` 或帧指针不再递增即停止。汇编入口与 `s0 = 0` 的用户态边界会自然截断，无标准序言的函数与尾调用则可能跳过帧。
- **输出交织或缺失**：检查是否有多 hart 并发 panic。`console::enter_panic()` 仅屏蔽常规日志，多核同时走无锁紧急通道时输出可能交织。
- **链接或启动异常**：按上文“新增运行时依赖验证流程”检查 `nm -u` 与 `.init_array` 构造期是否过早访问堆，并核对 [architecture.md](architecture.md) 中的汇编偏移与启动顺序约束。
