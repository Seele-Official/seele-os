# 构建、测试与调试

本文说明环境准备、构建与测试工作流、freestanding ABI 验证以及故障诊断实操。

## 环境与工具链

- **平台要求**：Linux x86-64（宿主机 glibc ≥ 2.28），Pixi 版本要求见 [pixi.toml](../pixi.toml)。
- **统一入口**：所有依赖均由 Pixi 管理。**始终通过 `pixi run` 调用构建、测试、格式化与交叉工具**，不直接调用宿主机二进制。

```bash
pixi install
```

远程工具链 channel 发布新版本时，仅刷新交叉工具链包并核对 `pixi.lock`：

```bash
pixi update riscv64-unknown-elf-gcc riscv64-unknown-elf-libstdcxx
pixi install
```

## 构建、运行与测试

### 常用任务

```bash
pixi run build                     # 配置并构建 build/kernel.elf（默认 Release preset）
pixi run qemu                      # 自动 setup/build/disk 并启动 QEMU（1 hart，build/）
pixi run qemu 4                    # 4 hart 启动
pixi run qemu 1 build-alt          # 使用指定构建目录
pixi run test                      # 汇总执行 test-host 与 test-kernel
pixi run test-host                 # 宿主机 GoogleTest + ASan/UBSan/LSan（build-host/）
pixi run test-host 'FdtTest.*'     # 透传 --gtest_filter
pixi run test-kernel               # 4 hart QEMU 内核自检 KTest（build-test/）
pixi run test-kernel 1 mm          # 1 hart 仅运行 mm 套件
pixi run disk                      # 单独重建 build/disk.img
pixi run clean <buildDir>          # 递归删除指定构建目录（谨慎确认路径）
```

使用说明：

- **参数与缓存**：`configure` / `build` 接受 `[buildDir] [preset]`（可用 preset 见 [CMakePresets.json](../CMakePresets.json)）；`configure` 在目标目录已存在 `CMakeCache.txt` 时跳过重配，因此对已配置目录传入不同 preset 会被静默忽略（应换用新的 `buildDir` 或先 `pixi run clean <buildDir>`），修改缓存变量须显式调用 `pixi run cmake`。
- **磁盘副作用**：`qemu`、`test-kernel` 与 `disk` 均会覆盖 `<buildDir>/disk.img`（1 MiB virtio-blk 测试盘，当前仅用于设备发现，内核尚不读写），请勿存放持久数据。
- **QEMU 运行与退出**：[tools/lib/qemu.ts](../tools/lib/qemu.ts) 以 `virt`、128 MiB RAM、`-bios default`（QEMU 内置 OpenSBI，可通过 `SEELE_BIOS` 覆盖）、`-serial stdio -monitor none` 启动（可通过 `SEELE_QEMU` 覆盖 QEMU 路径）。shell 中执行 `poweroff` 可正常关机退出；因未启用 monitor multiplexer 且 `Ctrl-C` 仅取消当前输入行，若内核卡死请在另一终端确认本次启动的 `qemu-system-riscv64` PID 后执行 `kill -TERM <PID>`。

### Debug 构建与参数覆写

默认 preset 为 Release（`-O2 -DNDEBUG`，日志默认编译阈值 `INFO`），所有配置均带 `-g`。Debug 构建额外开启 `_GLIBCXX_ASSERTIONS` 并将日志默认编译阈值设为 `DEBUG`（`SEELE_ASSERT` 在所有构建中均启用，不受 `NDEBUG` 控制）：

```bash
pixi run cmake --preset qemu-virt -B build-debug -DCMAKE_BUILD_TYPE=Debug
pixi run build build-debug
pixi run qemu 1 build-debug
```

内核容量、栈尺寸与日志编译过滤级别（`SEELE_LOG_LEVEL`）等 `SEELE_*` 参数全部由 [cmake/KernelConfig.cmake](../cmake/KernelConfig.cmake) 定义、校验并经 `-D` 同步注入 C++ 与汇编（头文件不设回退默认值）：

覆写值会持久写入该目录的 CMake 缓存，后续构建持续生效；建议使用独立构建目录，避免污染默认 `build/`：

```bash
pixi run cmake --preset qemu-virt -B build-custom -DSEELE_MAX_HARTS=8 -DSEELE_BOOT_STACK_SIZE=32768 -DSEELE_LOG_LEVEL=DEBUG
pixi run build build-custom
```

### 两套测试的定位

- **宿主机单测（`test-host`）**：运行在独立的 Pixi `host` 环境，使用 conda-forge 提供的 `gxx_linux-64`（GCC 16）。该环境开启 `-freflection`、GoogleTest 与 `-fsanitize=address,undefined -fno-sanitize-recover=all`，直接编译 [src/tests/host/](../src/tests/host/) 中的纯逻辑单测。
    - 通过定义 `SEELE_HOST=1`，[src/util/assert.h](../src/util/assert.h) 将断言失败输出到 `stderr` 并调用 `std::abort()` 以支持 `EXPECT_DEATH`。
    - 同理，[src/kernel/fs/lock.h](../src/kernel/fs/lock.h) 将 `FsMutex` 切换为 `std::mutex`，以在宿主机验证 VFS 与 `MemFs`。
- **内核态自检（`test-kernel`）**：使用 `qemu-virt-test` preset（Debug + `SEELE_TESTS=ON`，默认目录 `build-test/`），优化级别和日志阈值与默认 Release 不同。
    - `SEELE_TESTS=ON` 时编译 [src/kernel/test/](../src/kernel/test/) 下的 `KTEST_*` 用例（[ktest.h](../src/kernel/test/ktest.h)），经 `/chosen/bootargs` 传入 `test=<suite>[.<name>]` 或 `test=all` 过滤。
    - 运行完毕由 `sifive_test` 返回退出码 `0`/`1`。[tools/cli.ts](../tools/cli.ts) 默认附带 30 s 看门狗超时保护（超时退出码 `124`）。

## Freestanding ABI 与构建流水线

- **编译硬约束**：内核与用户程序共享 `seele_freestanding_options`（见 [CMakeLists.txt](../CMakeLists.txt)）：C++26、`-freflection -ffreestanding -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit -nostdlib -nostartfiles -static`。
- **运行时缺失项**：不提供 `std::terminate`、`atexit`/`__cxa_atexit`、`malloc`/`free`、libgcc 或 libatomic。工具链 freestanding 头文件额外提供仅限编译期（`consteval`）使用的 `<meta>` 反射支持。
- **静态对象与原子宽度**：局部静态对象须在单线程期首次构造，避免带非平凡析构的静态对象。`std::atomic` 限于目标原生 lock-free 宽度。
- **运行时归属**：
    - 共享 C 字符串库（`-fno-builtin`）：[src/libc/](../src/libc/)（内核 `seele_libc` 与用户 `seele_user_crt` 共用 `seele_string`）。
    - 内核 C++ 运行时与 `operator new/delete`：[src/kernel/cxx/](../src/kernel/cxx/)（失败统一转入 `panic`）。
    - 用户态 CRT 与 `#embed` 流水线：[src/user/CMakeLists.txt](../src/user/CMakeLists.txt) 编译独立 ELF（保留 `-g`）并用 `objcopy --strip-all` 生成裁剪镜像，由 [src/kernel/proc/user_programs.cc](../src/kernel/proc/user_programs.cc) 通过 C++26 `#embed` 嵌入内核 `.rodata`。
    - C 字符串接口使用仓库自带 `<string.h>` 而非 `<cstring>`。

### 新增运行时依赖验证流程

改动 `src/libc/`、`src/kernel/cxx/`、`src/user/crt/` 或引入新的标准库头文件/宽整数/原子操作时：

1. 在实际路径中覆盖正常与失败分支；新增链接段须核对 [src/kernel/linker.ld](../src/kernel/linker.ld) 保留规则。
2. 构建 Release 与 Debug，确认最终 ELF 均无未定义符号（以下 `nm -u` 均应无输出）：

```bash
pixi run build
pixi run riscv64-unknown-elf-nm -u build/kernel.elf build/user/*.elf
# build-debug 须先以 Debug 配置；否则 configure 会按默认 preset 生成 Release 构建
pixi run cmake --preset qemu-virt -B build-debug -DCMAKE_BUILD_TYPE=Debug
pixi run build build-debug
pixi run riscv64-unknown-elf-nm -u build-debug/kernel.elf build-debug/user/*.elf
```

3. 在 QEMU 中实际运行并覆盖相关路径。

## 调试与诊断实操

断言宏见 [src/util/assert.h](../src/util/assert.h)，panic 语义见 [panic.h](../src/kernel/diag/panic.h)，日志与格式串检查见 [console.h](../src/kernel/diag/console.h) 与 [src/util/format.h](../src/util/format.h)，帧指针栈回溯见 [stacktrace.cc](../src/kernel/diag/stacktrace.cc)。

### 地址符号化

使用与本次运行严格一致的 `kernel.elf`（或 `user/shell.elf`）：

```bash
pixi run riscv64-unknown-elf-addr2line -f -C -i -e build/kernel.elf 0x8020019a
```

- `-f` 输出函数名，`-C` 还原 C++ 符号，`-i` 展开内联帧。
- 栈回溯打印的是**返回地址**；因存在 2 字节 RVC 压缩指令，定位精确调用点时需结合反汇编（`riscv64-unknown-elf-objdump -d`）。

### 排查要点

- **完全无输出**：检查 QEMU 串口参数、`platform::attach_early_console()` 与驱动 `console::attach()` 挂接状态。
- **仅见 `abort() called`**：多为 Debug 下 `_GLIBCXX_ASSERTIONS` 触发（如空 `optional`/`expected`），从回溯 `#0` 向上定位调用点。
- **栈回溯提前截断**：仅回溯当前线程栈（或建线程前的本 hart 启动栈），遇到汇编入口、无标准序言函数、尾调用、`switch_thread()` 或 `s0 = 0`（用户态边界）会自然截断。
- **输出交织或缺失**：检查是否发生多 hart 并发 panic（`console::enter_panic()` 仅屏蔽常规日志，多核同时走无锁紧急通道可能交织）。
- **链接或启动异常**：按上文“新增运行时依赖验证流程”检查 `nm -u`、`.init_array` 构造期是否过早访问堆，以及 [architecture.md](architecture.md) 中的汇编偏移与启动顺序约束。
