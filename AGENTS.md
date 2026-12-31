# AGENTS.md

`seele-os` is an experimental 64-bit RISC-V kernel based on C++26.

## Operating Rules

- **Git & scope discipline.** Inspect `git status` and relevant diffs before editing. Preserve pre-existing user changes and staged state; never auto-commit. Stay strictly in scope—do not opportunistically refactor or restyle unrelated files.
- **Bound searches.** Search only `kernel/`, `user/`, `libs/`, `tests/`, `tools/`, `cmake/`, `docs/`, and root config files. Never scan `.pixi/`, `node_modules/`, `build/`, or `toolchain/` (managed dependencies, build outputs, or a separate repo).
- **Test suite discipline.** Use the existing in-kernel KTest suite (`kernel/test/`, `pixi run test-kernel`), host-side GoogleTest + ASan/UBSan suite (`tests/`, `pixi run test-host`), and TS tooling tests (`tools/test/`, `pixi run test-tools`), all aggregated under `pixi run test`. Adding cases to these suites is encouraged; do not create a separate test harness or temporary automated boot scripts.
- **Language conventions.** Code comments follow surrounding source (English). Project documentation (`README.md`, `docs/`) is written in Chinese while preserving code identifiers, paths, code blocks, and units verbatim. Keep source comments and docs in sync when behavior or cross-module contracts change.
- **Documentation hygiene.** Do not patch existing doc bullets or table cells by appending `;` clauses or nested parentheses—rewrite, split into sub-items, or move per-module details into header comments. Keep bullets to one claim (1–2 sentences), table cells to short phrases/single sentences, each cross-module fact in one canonical place, and non-goals strictly negative (delete items once implemented). Update architecture docs only when changing dependency direction, boot order, global lock order, cross-module invariants, or non-goals; keep [docs/architecture.md](docs/architecture.md) as the global skeleton and put subsystem deep dives (> ~20 lines) under `docs/arch/`.

## Context Routing (Read Before Editing)

Jump directly to the authoritative source headers and cross-module docs instead of scanning the repo blindly. Per-module API contracts, struct layouts, and config defaults live in source comments and [cmake/KernelConfig.cmake](cmake/KernelConfig.cmake). Use [README.md](README.md) for a high-level capability summary and [docs/conventions.md](docs/conventions.md) for naming, C++ Core Guidelines & freestanding rules, comments, and doc rules.

| Task Area                         | Primary Source Paths                                                                                                                           | Cross-Module Doc                                   |
| --------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------- |
| Boot & cross-module design        | `kernel/boot/` (`start.S`, `start.cc`, `stack.h`), `kmain.cc`, `arch/hart.*`, `linker.h`, `linker.ld`                                          | [docs/architecture.md](docs/architecture.md)       |
| Memory, Sv39 VM & heap            | `kernel/mm/` (`addr.h`, `kalloc.*`, `vm.*`, `heap.*`)                                                                                          | [docs/arch/mm.md](docs/arch/mm.md)                 |
| FDT, devices, drivers, I/O        | `libs/fdt/`, `libs/gpt/`, `libs/io/`, `libs/util/interface.h`, `kernel/platform/`, `dev/`, `drivers/`, `diag/console.*`, `diag/console_sink.h` | [docs/architecture.md](docs/architecture.md)       |
| Threads, user processes & locks   | `kernel/proc/`, `kernel/sched/`, `arch/trap.*`, `arch/tvec.S`, `concurrency/`, `libs/uapi/`                                                    | [docs/arch/proc-sched.md](docs/arch/proc-sched.md) |
| VFS, MemFs, DevFs & FatFs         | `libs/fs/` (`*.h`, `*.cc`, `fatfs/`), `kernel/fs/` (`vfs.*`, `backend/`)                                                                       | [docs/arch/fs.md](docs/arch/fs.md)                 |
| Logging, panic, backtrace & tests | `kernel/diag/` (`console.*`, `panic.*`, `stacktrace.*`), `libs/util/format.*`, `kernel/test/`, `tests/`, `tools/test/`                         | [docs/build.md](docs/build.md)                     |
| Runtime, ABI & build tools        | `libs/libc/`, `kernel/cxx/`, `user/crt/`, `CMakeLists.txt`, `cmake/`, `tools/`, `pixi.toml`                                                    | [docs/build.md](docs/build.md)                     |

## Hard Invariants & Gotchas

Defer per-module contracts to header comments and cross-module design to the docs above, but never violate these cross-cutting boundaries:

- **Freestanding ABI.** Authoritative rules live in [docs/build.md](docs/build.md). Compiled with `-fno-exceptions -fno-rtti -nostdlib -nostartfiles -static`. No host libc, libstdc++, libgcc, libatomic, compiler-rt, or `std::terminate` implementation. Kernel `abort()` lives in `kernel/cxx/abort.cc` so `libs/libc/` stays decoupled from `panic()`. Avoid non-trivial static destructors (`atexit`/`__cxa_atexit`) and new runtime/compiler-helper dependencies. Build knobs (`SEELE_*`, including `SEELE_UBSAN`) are defined in `cmake/KernelConfig.cmake` with no header fallback defaults.
- **Address, memory & boot ordering.** Preserve `Paddr`/`Vaddr`/`phys_range` types and explicit ownership/lifetimes. Prefer static storage or driver arenas for permanent device objects over heap allocation. Shared kernel root PTEs freeze after `vm::k::init()`; the high-half heap is only valid after `vm::enable()`. Switching from boot context into `idle()` is one-way (boot stacks are freed there). DTB and the `platform`-owned `fdt::Tree` live for kernel lifetime; keep `libs/fdt/` and `platform/` strictly below `drivers/` (no reverse includes). Keep `libs/io/`, `libs/gpt/`, `libs/fdt/`, and `libs/fs/` free of kernel headers, and keep `tests/` depending only on `libs/`. `libs/fs/` gets its mutex backend via `SEELE_FS_MUTEX_TARGET` (`kernel_fs_mutex` in `kernel/fs/backend/` vs `fs_mutex_host` in `libs/fs/host/`).
- **Hart model & hardware limits.** Kernel indexing (`cpus[]`, locks, boot stacks) uses dense `cpuid` stored in `tp` (coldboot hart = `cpuid 0`, arbitrary hardware `boot_hartid`), never sparse `hartid`. There is currently no cross-hart TLB shootdown and no floating-point register context save/restore: code that changes live mappings visible to other harts, or uses FP in kernel/user context, must address these first.
- **Concurrency & output locking.** Never sleep, yield, or schedule while holding a spinlock. Verify concurrency contracts before changing shared state, interrupts, page tables, or secondary hart launch (`sbi::hart_start`). Kernel log output lock order is `console` -> `console::Sink` (UART); interactive `io::CharDevice` writes take `Mutex` -> device spinlock (releasing the spinlock before sleeping), UART IRQs take only the device spinlock, and panic switches to lockless polling.

## Environment, Commands & Formatting (Pixi-First)

All commands run from the repository root via Pixi ([pixi.toml](pixi.toml) is canonical), which defines three orthogonal environments: `default` (RV64GC OS cross-compilation), `host` (host C++ GoogleTest), and `tools` (Node/TS CLI, N-API build, QEMU, formatting). Do not invoke host-installed compilers, CMake, Ninja, `clang-format`, `pnpm`, or QEMU, hardcode `.pixi/envs/.../bin` paths, or install duplicate dependencies; prefer a Pixi task, otherwise use the direct tool fallback below.

| Goal                         | Command                               | Notes                                                                                            |
| ---------------------------- | ------------------------------------- | ------------------------------------------------------------------------------------------------ |
| Install default / all envs   | `pixi install` / `pixi install --all` | `default` covers OS cross-builds; `--all` adds `host` and `tools`                                |
| Install Node/TS script deps  | `pixi run setup`                      | Runs `pnpm --dir tools install` (`tools` env)                                                    |
| Configure CMake              | `pixi run configure`                  | `[buildDir] [preset]` (default `build/qemu-virt qemu-virt`); skips if cache exists               |
| Build OS targets             | `pixi run build`                      | `[buildDir] [preset]` (default `build/qemu-virt qemu-virt`); runs `configure`                    |
| Build user ELFs only         | `pixi run build-user`                 | `[buildDir] [preset]` (default `build/qemu-virt qemu-virt`); builds `user_bins`                  |
| Run all tests                | `pixi run test`                       | Runs `test-host` (`host`), `test-tools` (`tools`), and `test-kernel` (`tools`)                   |
| Run host unit tests          | `pixi run test-host`                  | `[filter] [buildDir]` (default `* build/host-tests`); GoogleTest + ASan/UBSan (`host` env)       |
| Type-check TS tooling        | `pixi run tsc`                        | Runs `tsc -p tools/tsconfig.json --noEmit` (`tools` env)                                         |
| Build N-API fs addon         | `pixi run build-napi`                 | Builds `build/fs-napi/seele_fs_napi.node` (`tools` env)                                          |
| Run TS tooling tests         | `pixi run test-tools`                 | Runs `node --test tools/test/*.test.ts` (`tools` env, runs `build-napi`)                         |
| Run in-kernel KTest in QEMU  | `pixi run test-kernel`                | `[harts] [filter] [buildDir]` (default `4 all build/qemu-virt-test`); `tools` env, auto-builds   |
| Run formatting & pre-commit  | `pixi run format`                     | Runs `pre-commit run --all-files` (`tools` env, tracked files)                                   |
| Boot QEMU (1 hart / 4 harts) | `pixi run qemu` / `pixi run qemu 4`   | `[harts] [buildDir] [preset]` (default `1 build/qemu-virt qemu-virt`)                            |
| Build user ELFs & pack disks | `pixi run disk`                       | `[buildDir] [preset]` (default `build/qemu-virt qemu-virt`); writes `disk.img` and `scratch.img` |
| Pack disks from built ELFs   | `pixi run pack-disk`                  | `[buildDir]` (default `build/qemu-virt`); skips OS build (`tools` env)                           |
| Remove a build directory     | `pixi run clean [buildDir]`           | Runs `cmake -E rm -rf` (default `build`); never pass repo root or user dirs                      |

- **Debug preset.** Use `qemu-virt-debug` directly for Debug builds:

    ```bash
    pixi run build build/qemu-virt-debug qemu-virt-debug
    ```

- **Direct tool fallback.** Use `pixi run <tool> ...` (for `default` env tools like `cmake` and `riscv64-unknown-elf-*`) or `pixi run -e tools <tool> ...` (for `tools` env tools like `pre-commit`) only when no task covers the operation:

    ```bash
    pixi run cmake --preset qemu-virt -B build/custom -DSEELE_MAX_HARTS=8
    pixi run build build/custom
    ```

- **Task side effects & dependencies.** `qemu` and `test-kernel` already run `build`/`pack-disk`; `disk` runs `build-user`/`pack-disk`; `test-host` configures and builds `build/host-tests`. `pack-disk`, `disk`, `qemu`, and `test-kernel` overwrite `<buildDir>/disk.img` and `<buildDir>/scratch.img`. `configure` skips when `CMakeCache.txt` exists, so passing a different preset to an already-configured directory is ignored.
- **Toolchain boundary.** `toolchain/` is a separate repo (`seele-toolchain`). Do not edit `toolchain/`, upgrade dependencies, or rewrite lockfiles for normal kernel work. Diagnose environment issues via [docs/build.md](docs/build.md) and report missing prerequisites honestly.
- **Formatting & pre-commit.**
    - Formatting goes through pre-commit only: `pixi run format` for tracked files, `pixi run -e tools pre-commit run --files <files>` for new untracked files (do not stage them just to make `--all-files` see them). Do not run `clang-format` on hand-picked files or invent formatting scripts.
    - Hook coverage ([.pre-commit-config.yaml](.pre-commit-config.yaml)): general file hygiene, C/C++ (`clang-format` from the `tools` env), and Prettier (`.ts`, `.md`, `.json`, `.yaml`/`.yml`).
    - Auto-fixing hooks exit non-zero after edits: inspect the diff and re-run until clean. Never bypass failing hooks. If a full run touches unrelated files, discard those unrelated formatting edits while preserving pre-existing user changes.

## Verification & Handoff

Never treat a clean build as proof of correctness. Match verification to what changed (all tools via `pixi run`):

| Change Type                                            | Required Verification                                                                                                                                                                                       |
| ------------------------------------------------------ | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Kernel code                                            | `pixi run build` + `pixi run test` (or targeted `test-host`/`test-kernel`) + interactive QEMU shell check when shell/boot path is touched (if you cannot drive the serial console, report it as unverified) |
| Host-testable logic / host tests                       | `pixi run test-host` (ASan/UBSan/LSan)                                                                                                                                                                      |
| TS tooling / `tools/fs_napi/`                          | `pixi run tsc` + `pixi run test-tools`                                                                                                                                                                      |
| ABI, `libs/libc/`, `kernel/cxx/`, `user/crt/`, runtime | Release & Debug builds + `pixi run riscv64-unknown-elf-nm -u build/qemu-virt/kernel.elf build/qemu-virt/user/*.elf` and `build/qemu-virt-debug/...` (expect no output) per [docs/build.md](docs/build.md)   |
| Struct layout, page table, boot stack                  | Add/update layout & offset `static_assert`s + Debug build + `pixi run test-kernel` / QEMU run                                                                                                               |
| Multi-hart / shared state / locks                      | `pixi run test-kernel` (4 harts) and/or multi-hart boot (`pixi run qemu 4`)                                                                                                                                 |
| Docs-only                                              | Skip kernel rebuild; check referenced tasks/args against `pixi.toml`, paths & relative links exist + Prettier + `git diff --check`                                                                          |

- **QEMU shutdown hygiene.** Exit with the shell's `poweroff` command. `-serial stdio -monitor none` disables `Ctrl-A X`, and `Ctrl-C` in the shell only cancels the current input line; if `poweroff` is unavailable (e.g. the kernel hung), terminate only the specific QEMU process you launched; never bulk-kill unrelated QEMU instances.
- **Final handoff.** Review the full diff and run `git diff --check`. Summarize what changed, which checks actually ran (including any failures), and what remains unverified—never claim checks you did not run.
