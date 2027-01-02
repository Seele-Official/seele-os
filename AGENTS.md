# AGENTS.md

`seele-os` is an experimental 64-bit RISC-V kernel based on C++26. This file holds agent operating rules, context routing, cross-cutting invariants, commands, and verification requirements.

## Operating Rules

- **Inspect before editing.** Check `git status` and relevant diffs before making changes.
- **Preserve user state.** Keep pre-existing user changes and staged state intact, and never auto-commit.
- **Stay in scope.** Do not opportunistically refactor or restyle unrelated files.
- **Bound searches.** Search only `kernel/`, `user/`, `libs/`, `tests/`, `tools/`, `cmake/`, `docs/`, and root config files.
- **Skip managed trees.** Never scan `.pixi/` or `node_modules/` (managed dependencies), `build/` (build outputs), or `toolchain/` (a separate repo).
- **Reuse existing test suites.** Add cases to the suites listed under [Verification & Handoff](#verification--handoff) instead of creating a separate harness or temporary automated boot scripts.
- **Comment language.** Code comments follow the surrounding source, which is English.
- **Documentation language.** Project documentation (`README.md`, `docs/`) is written in Chinese, with code identifiers, paths, code blocks, and units kept verbatim.
- **Keep comments and docs in sync.** Update both when behavior or cross-module contracts change.
- **Documentation hygiene.** Follow the doc rules in [docs/conventions.md](docs/conventions.md). The most frequently violated ones are:
    - Never patch an existing bullet or table cell with appended `;` clauses or nested parentheses. Rewrite it, split it into sub-items, or move per-module details into header comments.
    - Keep each bullet to one claim (1–2 sentences) and each table cell to a short phrase or single sentence.
    - Expand each cross-module fact in exactly one canonical place, and link to it elsewhere.
    - Keep non-goal lists strictly negative, and delete items once implemented.
    - Update architecture docs only when changing dependency direction, boot order, global lock order, cross-module invariants, or non-goals.

## Context Routing (Read Before Editing)

Jump directly to the authoritative source headers and cross-module docs instead of scanning the repo blindly.

- **Per-module contracts.** API contracts and struct layouts live in source comments.
- **Config defaults.** `SEELE_*` knobs and their defaults live in [cmake/KernelConfig.cmake](cmake/KernelConfig.cmake).
- **Overview and conventions.** Use [README.md](README.md) for a capability summary and [docs/conventions.md](docs/conventions.md) for naming, C++ and TypeScript rules, comments, and doc rules.

| Task Area                    | Primary Source Paths                                                                                                                | Cross-Module Doc                                   |
| ---------------------------- | ----------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------- |
| Boot & cross-module design   | `kernel/boot/`, `kernel/kmain.cc`, `kernel/arch/hart.*`, `kernel/linker.*`                                                          | [docs/architecture.md](docs/architecture.md)       |
| Memory, Sv39 VM & heap       | `kernel/mm/`                                                                                                                        | [docs/arch/mm.md](docs/arch/mm.md)                 |
| FDT, devices, drivers & I/O  | `libs/fdt/`, `libs/gpt/`, `libs/io/`, `libs/util/interface.h`, `kernel/platform/`, `kernel/dev/`, `kernel/drivers/`                 | [docs/architecture.md](docs/architecture.md)       |
| Threads, processes & locks   | `kernel/proc/`, `kernel/sched/`, `kernel/concurrency/`, `kernel/syscall/`, `kernel/arch/trap.*`, `kernel/arch/tvec.S`, `libs/uapi/` | [docs/arch/proc-sched.md](docs/arch/proc-sched.md) |
| VFS, MemFs, DevFs & FatFs    | `libs/fs/`, `kernel/fs/`                                                                                                            | [docs/arch/fs.md](docs/arch/fs.md)                 |
| Logging, panic, backtrace    | `kernel/diag/`, `libs/util/format.*`                                                                                                | [docs/build.md](docs/build.md)                     |
| Tests                        | `libs/ktest/`, `kernel/test/`, `tests/`, `tools/test/`                                                                              | [docs/build.md](docs/build.md)                     |
| Userland (init, sh, toolbox) | `user/init/`, `user/sh/`, `user/toolbox/`, `user/tests/`, `tools/disk.json`                                                         | [docs/arch/userland.md](docs/arch/userland.md)     |
| Runtime, ABI & build tools   | `libs/libc/`, `kernel/cxx/`, `user/crt/`, `CMakeLists.txt`, `cmake/`, `tools/`, `pixi.toml`                                         | [docs/build.md](docs/build.md)                     |

## Hard Invariants & Gotchas

Per-module contracts live in header comments and cross-module design lives in the docs above. Never violate these cross-cutting boundaries:

### Freestanding ABI

Authoritative rules live in [docs/build.md](docs/build.md).

- **Compile flags.** Code is built with `-fno-exceptions -fno-rtti -nostdlib -nostartfiles -static`.
- **No host runtime.** There is no host libc, libstdc++, libgcc, libatomic, compiler-rt, or `std::terminate` implementation.
- **No new runtime dependencies.** Avoid non-trivial static destructors (`atexit`/`__cxa_atexit`) and new runtime or compiler-helper dependencies.
- **`abort()` placement.** Kernel `abort()` lives in `kernel/cxx/abort.cc` so `libs/libc/` stays decoupled from `panic()`.
- **Build knobs.** `SEELE_*` knobs, including `SEELE_UBSAN`, are defined in `cmake/KernelConfig.cmake` with no header fallback defaults.

### Memory, Lifetime & Boot Ordering

- **Strong address types.** Preserve the `Paddr`/`Vaddr`/`phys_range` types and explicit ownership and lifetimes.
- **Static device objects.** Prefer static storage or driver arenas over heap allocation for permanent device objects.
- **Paging order.** Shared kernel root PTEs freeze after `vm::k::init()`, and the high-half heap is only valid after `vm::enable()`.
- **One-way idle handoff.** Switching from boot context into `idle()` is one-way because boot stacks are freed there.
- **FDT lifetime.** The DTB and the `platform`-owned `fdt::Tree` live for the kernel lifetime.

### Dependency Direction

- **FDT below drivers.** Keep `libs/fdt/` and `platform/` strictly below `drivers/`, with no reverse includes.
- **Kernel-free libraries.** Keep `libs/io/`, `libs/gpt/`, `libs/fdt/`, `libs/fs/`, and `libs/ktest/` free of kernel headers.
- **Host tests.** `tests/` depends only on `libs/`.
- **FS mutex backend.** `libs/fs/` gets its mutex backend via `SEELE_FS_MUTEX_TARGET`: `kernel_fs_mutex` in `kernel/fs/backend/` for the kernel, `fs_mutex_host` in `libs/fs/host/` for host builds.

### Harts & Hardware Limits

- **Dense `cpuid`.** Kernel indexing (`PerHart<T>` shards, lock owners, boot stacks) uses the dense `cpuid` stored in `tp`, never the sparse hardware `hartid`.
- **Coldboot hart.** The coldboot hart is `cpuid 0` and may have an arbitrary hardware `boot_hartid`.
- **No TLB shootdown.** Code that changes live mappings visible to other harts must first add cross-hart TLB shootdown.
- **No FP context.** Code that uses floating point in kernel or user context must first add FP register save/restore.

### Concurrency & Output Locking

- **No sleeping under spinlocks.** Never sleep, yield, or schedule while holding a spinlock.
- **Check contracts first.** Verify concurrency contracts before changing shared state, interrupts, page tables, or secondary hart launch (`sbi::hart_start`).
- **Log output.** Kernel log output takes `console` -> `console::Sink` (UART).
- **Interactive output.** `io::CharDevice` writes take `Mutex` -> device spinlock, and release the spinlock before sleeping.
- **UART IRQs.** UART interrupt handlers take only the device spinlock.
- **Panic output.** Panic switches to lockless polling.

## Environment, Commands & Formatting (Pixi-First)

All commands run from the repository root via Pixi. [pixi.toml](pixi.toml) is canonical and defines three orthogonal environments: `default` (RV64GC OS cross-compilation), `host` (host C++ GoogleTest), and `tools` (Node/TS CLI, N-API build, QEMU, formatting).

- **No host tools.** Do not invoke host-installed compilers, CMake, Ninja, `clang-format`, `pnpm`, or QEMU.
- **No hardcoded env paths.** Do not hardcode `.pixi/envs/.../bin` paths or install duplicate dependencies.
- **Tasks first.** Prefer a Pixi task, otherwise use the direct tool fallback below.

| Goal                          | Command                               | Arguments (defaults)                                                                | Notes                              |
| ----------------------------- | ------------------------------------- | ----------------------------------------------------------------------------------- | ---------------------------------- |
| Install default / all envs    | `pixi install` / `pixi install --all` | —                                                                                   | `--all` adds `host` and `tools`    |
| Install Node/TS script deps   | `pixi run setup`                      | —                                                                                   | Runs `pnpm --dir tools install`    |
| Configure CMake               | `pixi run configure`                  | `[buildDir] [preset]` (`build/qemu-virt qemu-virt`)                                 | Skips if cache exists              |
| Build OS targets              | `pixi run build`                      | `[buildDir] [preset]` (`build/qemu-virt qemu-virt`)                                 | Runs `configure`                   |
| Build user ELFs only          | `pixi run build-user`                 | `[buildDir] [preset]` (`build/qemu-virt qemu-virt`)                                 | Builds `user_bins`                 |
| Run all tests                 | `pixi run test`                       | —                                                                                   | Runs the three suites below        |
| Run host unit tests           | `pixi run test-host`                  | `[filter] [buildDir]` (`* build/host-tests`)                                        | GoogleTest + ASan/UBSan            |
| Type-check TS tooling         | `pixi run tsc`                        | —                                                                                   | Uses `tools/tsconfig.json`         |
| Build N-API fs addon          | `pixi run build-napi`                 | —                                                                                   | Writes `build/fs-napi/`            |
| Run TS tooling tests          | `pixi run test-tools`                 | —                                                                                   | Runs `build-napi` first            |
| Run in-kernel KTest (Debug)   | `pixi run test-kernel`                | `[harts] [filter] [buildDir] [extraArgs]` (`4 all build/qemu-virt-test ""`)         | Auto-builds and uses `snapshot=on` |
| List registered KTest cases   | `pixi run test-kernel-list`           | `[filter] [buildDir]` (`all build/qemu-virt-test`)                                  | Lists matching cases and exits 0   |
| Run in-kernel KTest (Rel -O2) | `pixi run test-kernel-release`        | `[harts] [filter] [buildDir] [extraArgs]` (`4 all build/qemu-virt-test-release ""`) | Release `-O2` KTest                |
| Run formatting & pre-commit   | `pixi run format`                     | —                                                                                   | Tracked files only                 |
| Boot QEMU                     | `pixi run qemu`                       | `[harts] [buildDir] [preset]` (`1 build/qemu-virt qemu-virt`)                       | Auto-builds                        |
| Build user ELFs & pack disks  | `pixi run disk`                       | `[buildDir] [preset]` (`build/qemu-virt qemu-virt`)                                 | Writes disk images                 |
| Pack disks from built ELFs    | `pixi run pack-disk`                  | `[buildDir]` (`build/qemu-virt`)                                                    | Skips OS build                     |
| Pack disks if inputs changed  | `pixi run pack-disk-if-changed`       | `[buildDir]` (`build/qemu-virt`)                                                    | Skips mkfs when stamp matches      |
| Remove a build directory      | `pixi run clean`                      | `[buildDir]` (`build`)                                                              | Never pass repo root or user dirs  |

- **Debug preset.** Use `qemu-virt-debug` directly for Debug builds:

    ```bash
    pixi run build build/qemu-virt-debug qemu-virt-debug
    ```

- **Direct tool fallback.** Only when no task covers the operation, use `pixi run <tool> ...` for `default` env tools (such as `cmake` and `riscv64-unknown-elf-*`) or `pixi run -e tools <tool> ...` for `tools` env tools (such as `pre-commit`):

    ```bash
    pixi run cmake --preset qemu-virt -B build/custom -DSEELE_MAX_HARTS=8
    pixi run build build/custom
    ```

- **Task dependencies.** `qemu` runs `build` and `pack-disk`, `test-kernel*` runs `build` and `pack-disk-if-changed`, `disk` runs `build-user` and `pack-disk`, and `test-host` configures and builds `build/host-tests`.
- **Disk image overwrites.** `pack-disk`, `disk`, and `qemu` overwrite `<buildDir>/disk.img` and `<buildDir>/scratch.img`. `test-kernel*` mounts both images with QEMU `snapshot=on` and only repacks when inputs change.
- **Configure cache.** `configure` skips when `CMakeCache.txt` exists, so passing a different preset to an already-configured directory is ignored.
- **Toolchain boundary.** `toolchain/` is a separate repo (`seele-toolchain`). Do not edit it, upgrade dependencies, or rewrite lockfiles for normal kernel work.
- **Environment issues.** Diagnose them via [docs/build.md](docs/build.md) and report missing prerequisites honestly.
- **Formatting & pre-commit.**
    - Format only through pre-commit: `pixi run format` for tracked files, `pixi run -e tools pre-commit run --files <files>` for new untracked files.
    - Do not stage untracked files just to make `--all-files` see them.
    - Do not run `clang-format` on hand-picked files or invent formatting scripts.
    - Hooks ([.pre-commit-config.yaml](.pre-commit-config.yaml)) cover general file hygiene, C/C++ via `clang-format`, and Prettier for `.ts`, `.md`, `.json`, `.yaml`, and `.yml`.
    - Auto-fixing hooks exit non-zero after edits. Inspect the diff and re-run until clean, and never bypass failing hooks.
    - If a full run touches unrelated files, discard those formatting edits while preserving pre-existing user changes.

## Verification & Handoff

Never treat a clean build as proof of correctness. Match verification to what changed, and run all tools via `pixi run`.

Test suites, all aggregated under `pixi run test`:

- **KTest.** In-kernel tests in `kernel/test/`, run with `pixi run test-kernel`.
- **Host tests.** GoogleTest + ASan/UBSan tests in `tests/`, run with `pixi run test-host`.
- **TS tooling tests.** Node tests in `tools/test/`, run with `pixi run test-tools`.

| Change Type                                   | Required Verification                                          |
| --------------------------------------------- | -------------------------------------------------------------- |
| Kernel code                                   | `build` + `test` (or targeted `test-host` / `test-kernel`)     |
| Shell or boot path                            | Additionally, an interactive QEMU shell check                  |
| Host-testable logic / host tests              | `test-host` (ASan/UBSan/LSan)                                  |
| TS tooling / `tools/fs_napi/`                 | `tsc` + `test-tools`                                           |
| ABI, `libs/libc/`, `kernel/cxx/`, `user/crt/` | Release & Debug builds + `nm -u` check                         |
| Struct layout, page table, boot stack         | Layout & offset `static_assert`s + Debug build + `test-kernel` |
| Multi-hart / shared state / locks             | 4-hart `test-kernel` and/or `qemu 4`                           |
| Docs-only                                     | Link, task & argument check + Prettier + `git diff --check`    |

- **`nm -u` check.** Run `pixi run riscv64-unknown-elf-nm -u` on `kernel.elf` and `user/*.elf` in both `build/qemu-virt/` and `build/qemu-virt-debug/`, and expect no output. The full steps are in [docs/build.md](docs/build.md).
- **Docs-only check.** Skip the kernel rebuild, check referenced tasks and arguments against `pixi.toml`, and confirm paths and relative links exist.
- **Unverified console.** If you cannot drive the serial console, report the QEMU shell check as unverified.
- **QEMU shutdown.** Exit with the shell's `poweroff` command. `-serial stdio -monitor none` disables `Ctrl-A X`, and `Ctrl-C` in the shell only cancels the current input line.
- **Hung QEMU.** If `poweroff` is unavailable, terminate only the specific QEMU process you launched, and never bulk-kill unrelated QEMU instances.
- **Final handoff.** Review the full diff and run `git diff --check`.
- **Honest summary.** Summarize what changed, which checks actually ran (including failures), and what remains unverified. Never claim checks you did not run.
