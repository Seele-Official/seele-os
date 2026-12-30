# 代码与文档约定

本文约定 C++ 与 TypeScript 规范、注释、文档与提交前检查。改动已有代码时保持与相邻模块一致，不为统一风格扩大范围。

## C++ 命名与类型形态

- **类型按形态分大小写**：
    - `snake_case`：纯数据聚合（无用户声明构造函数、无成员函数、无虚函数，仅 public 数据成员）。
    - `PascalCase`：有封装、成员函数、构造/析构或虚函数的类；仿标准库协议的轻量辅助类型允许沿用小写。
- **函数、变量、参数、模板参数与 concept 均用 `snake_case`**：动作函数用动词短语，容器接口沿用标准库命名；布尔量优先用 `is_`/`has_` 前缀，计数/字节数/地址边界可用 `_count`/`_size`/`_base`/`_end` 后缀。
- **命名空间全小写**，保持简短。
- **成员变量**：封装类成员用 `m_` 前缀（不加 `this->`）；无 `m_` 前缀的公开数据成员在成员函数内必须通过 `this->` 访问。
- **文件级符号与常量**：内部可变状态用 `g_` 前缀；常量统一使用 `UPPER_SNAKE_CASE`。
- **修饰符顺序与精简**：按 `static` / `inline` / `constexpr` / `const` 惯用顺序书写（由 `.clang-format` 统一规范），避免语义冗余修饰符。

## C++ 规范

默认遵循 [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines)（RAII、值语义、`enum class`、显式初始化与转换、`constexpr`/`static_assert`、`[[nodiscard]]`/`noexcept`、头文件自包含等）。以下仅列出本内核在 freestanding 环境下的偏离与补充约束：

- **无异常、无 RTTI**：编译约束见 [构建、测试与调试](build.md)；代码中不使用 `throw`/`try`、`dynamic_cast` 与 `typeid`。可恢复错误通过返回值、`std::optional` 或 `std::expected` 显式表达，不依赖 `abort()` 或终止路径做错误处理。
- **错误处理分界**：内核小堆 `new` 耗尽时直接 panic（见 [new.cc](../kernel/cxx/new.cc)），不为普通内核对象分配使用 `new (std::nothrow)` 判空。内核不变量违反与调用方契约错误一律使用 `SEELE_ASSERT` 或 `panic`。
- **可恢复错误传播**：`Result<T>`（[result.h](../libs/util/result.h) 的 `std::expected<T, int64_t>`）仅用于真实运行期可恢复错误与用户态边界输入错误。接口须明确是否留下部分修改，不静默修正非法输入。
- **静态存储优先与显式所有权**：内核生命周期对象优先使用静态存储或静态 arena（placement new），避免为永久对象分配堆页；裸指针不隐含所有权，动态资源优先由 [UniquePtr](../libs/util/unique_ptr.h)、[UniqueResource](../libs/util/unique_resource.h) 或 [RefPtr](../libs/util/ref_ptr.h) 持有并明确释放者与生命周期。
- **锁与并发**：锁优先使用 RAII（`Spinlock` + `LockGuard`），局部关中断区间使用 `IntrGuard`，避免手写配对的 `sstatus.SIE` 开关；锁序与睡眠/调度前提（如禁止持自旋锁睡眠或调度）见 [系统架构](architecture.md) 与 [schedule.h](../kernel/sched/schedule.h)。`std::atomic` 显式指定内存序并说明同步意图。
- **强类型地址与段约束**：物理/虚拟地址统一使用 `Paddr`/`Vaddr`，经由 [addr.h](../kernel/mm/addr.h) 与 [vm.h](../kernel/mm/vm.h) 边界函数转换，不以裸整数替代。

## TypeScript 规范

适用于 [tools/](../tools/) 下的宿主工具脚本。默认遵循 [Google TypeScript Style Guide](https://google.github.io/styleguide/tsguide.html)（标识符采用 `camelCase`/`PascalCase`/`UPPER_SNAKE_CASE`，文件名沿用 `snake_case`），并结合 _Effective TypeScript_ 的类型设计原则补充以下约束：

- **异常优先，禁用 Go 式错误返回**：失败路径一律抛出 `Error`（保留 `cause` 上下文），由顶层 CLI 统一捕获并设置退出码。不用返回 `undefined`/`null` 或 `{ ok, error }` 包装来表达失败。
- **把 optional 与 `undefined` 限制在边界**：`?` 与 `T | undefined` 仅限外部输入边界（CLI 选项、JSON 配置、外部 API）以及语义上“查无此项”的查询结果。内部函数签名、领域模型与中间数据结构不向下透传可选值，也不主动引入 `null` 混用。
- **Parse, don't validate**：外部输入在入口处经 `zod` 一次性解析，并补齐默认值或派生字段为确定类型。解析通过后由类型系统兜底，内部逻辑不再重复校验或防御性判空。
- **用可辨识联合替代可选字段包**：仅在特定模式下存在的字段必须建模为带字面量标签的 Discriminated Union，并在分支中保持穷尽检查。禁止将互斥字段平铺为同一对象的多个可选属性。
- **避免无意义判空与不安全断言**：避免平行数组按索引互查触发 `noUncheckedIndexedAccess` 的防御性判空，应通过迭代器遍历或将关联数据封装在同一对象中。禁止使用 `any` 及无依据的 `as` / `!` 断言，未知边界输入统一用 `unknown` 收窄。
- **Node 原生 TS 与模块约束**：遵循 [tsconfig.json](../tools/tsconfig.json) 的 `erasableSyntaxOnly` 与 `verbatimModuleSyntax`，不使用 `enum`、`namespace` 与参数属性。类型导入显式写 `import type`，相对导入保留 `.ts` 后缀，资源清理优先使用 `using` / `await using`。

## 注释

- 解释**意图、不变量与取舍**，不复述代码，不替代文档。
- **不得在注释中引用文档路径或章节号**；代码注释只描述当前文件与接口契约。
- 头文件写接口契约（参数范围、所有权、失败语义、调用时机与并发前提）；实现文件写局部机制与边界。
- 区间、方向与单位须明确（如半开区间 `[begin, end)`、字节/页），不留模糊表述；代码变更时同步更新注释。
- 不留无边界的 `TODO` 占位；未实现项统一记录在对应文档的限制/后续列表中。

## 文档规则

文档只回答代码局部回答不了的问题：架构方向、跨模块契约、设计取舍、操作流程与约定。

- **文档边界**：开篇说明定位；[README](../README.md) 只做入口，不重复子系统细节。
- **分层与拆页阈值**：[architecture.md](architecture.md) 保持为全局骨架。仅当某子系统的跨模块设计超过约 20 行时，才在 `docs/arch/` 下独立建页；单模块细节留在源码注释。
- **禁止补丁式追加**：更新已有文档时，禁止用 `；` 或嵌套括号向原句硬塞新机制。信息变多时应重写该段、拆为二级条目或下沉到源码注释。
- **粒度红线**：单条列表项只表达一个主张（建议 1–2 句，避免分号串联）。表格单元格仅放短语或单句索引，超过约 50 字改用小节与列表。
- **单一落点与非目标约束**：同一跨模块事实只在一处主落点展开，其余章节用短名引用。限制/非目标章节只记录尚未支持项，功能落地后直接删去对应条目，不改写成已实现清单。
- **架构文档更新门槛**：日常功能开发默认只更新源码注释。仅当改变模块依赖方向、启动顺序、全局锁序、跨模块不变量或非目标清单时才更新架构文档。
- **现状与计划分离**：正文只陈述当前已实现行为，未实现或后续规划单独列出。
- **只链接文件，不链接章节号**：单模块接口契约、参数默认值、宏与字段布局以源码注释和构建脚本为唯一真源，不抄进文档。
- **合并即删除旧内容**，中文行文，代码标识符、路径、代码块与单位保持原样。契约变更时同步更新文档与索引。

## 提交前

- **格式化**：统一运行 `pixi run format`（覆盖 C/C++、TS、Markdown、JSON、YAML 及基础文本）；未跟踪文件用 `pixi run -e tools pre-commit run --files <files>`。
- **代码变更**：至少运行 `pixi run build` 与 `pixi run test`（或针对性的 `test-host`/`test-kernel`），涉及 shell 或启动路径时在 QEMU 中交互验证；涉及 ABI/libc/运行时时补跑 Debug 构建并核对 `nm -u`，涉及布局时新增/更新 `static_assert` 并跑 Debug 构建，涉及多 hart 共享状态或锁时跑 4 hart `test-kernel` 或 `pixi run qemu 4`（步骤见 [构建、测试与调试](build.md)）。
- **TypeScript 工具变更**：运行 `pixi run tsc` 做类型检查并执行 `pixi run test-tools`。
- **纯文档变更**：对照 [pixi.toml](../pixi.toml) 核对引用的任务与参数，核对默认值、路径与相对链接是否存在及格式化结果，不必机械重编译内核。
- **说明变更与边界**：提交/交接时明确写出改动、已执行的验证及未覆盖路径，不把“编译通过”当作功能验证。
