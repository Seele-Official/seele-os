# AGENTS.md

`seele-os` is an experimental 64-bit RISC-V kernel based on C++26.

## Operating Rules

- **Git & scope discipline.** Inspect `git status` and relevant diffs before editing. Preserve pre-existing user changes and staged state; never auto-commit. Stay strictly in scope—do not opportunistically refactor or restyle unrelated files.
- **Bound searches.** Search only `src/`, `docs/`, `tools/`, `cmake/`, and root config files. Never scan `.pixi/`, `node_modules/`, `build*/`, or `toolchain/` (managed dependencies, build outputs, or a separate repo).
- **Test suite discipline.** Use the existing in-kernel KTest suite (`src/kernel/test/`, `pixi run test-kernel`) and host-side GoogleTest + ASan/UBSan suite (`src/tests/host/`, `pixi run test-host`, aggregated under `pixi run test`). Adding cases to these suites is encouraged; do not create a separate test harness or temporary automated boot scripts.
- **Language conventions.** Code comments follow surrounding source (English). Project documentation (`README.md`, `docs/`) is written in Chinese while preserving code identifiers, paths, code blocks, and units verbatim. Keep source comments and docs in sync when behavior or cross-module contracts change.
- **Documentation hygiene.** Do not patch existing doc bullets or table cells by appending `;` clauses or nested parentheses—rewrite, split into sub-items, or move per-module details into header comments. Keep bullets to one claim (1–2 sentences), table cells to short phrases/single sentences, each cross-module fact in one canonical place, and non-goals strictly negative (delete items once implemented). Update architecture docs only when changing dependency direction, boot order, global lock order, cross-module invariants, or non-goals; keep [docs/architecture.md](docs/architecture.md) as the global skeleton and put subsystem deep dives (> ~20 lines) under `docs/arch/`.

## Context Routing (Read Before Editing)

Jump directly to the authoritative source headers and cross-module docs instead of scanning the repo blindly. Per-module API contracts, struct layouts, and config defaults live in source comments and [cmake/KernelConfig.cmake](cmake/KernelConfig.cmake). Use [README.md](README.md) for a high-level capability summary and [docs/conventions.md](docs/conventions.md) for naming, C++ Core Guidelines & freestanding rules, comments, and doc rules.

| Task Area                         | Primary Source Paths                                                                                                    | Cross-Module Doc                                   |
| --------------------------------- | ----------------------------------------------------------------------------------------------------------------------- | -------------------------------------------------- |
| Boot & cross-module design        | `src/kernel/boot/` (`start.S`, `start.cc`, `stack.h`), `kmain.cc`, `arch/hart.*`, `linker.h`, `linker.ld`               | [docs/architecture.md](docs/architecture.md)       |
| Memory, Sv39 VM & heap            | `src/kernel/mm/` (`addr.h`, `kalloc.*`, `vm.*`, `heap.*`)                                                               | [docs/arch/mm.md](docs/arch/mm.md)                 |
| FDT, devices, drivers, I/O        | `src/kernel/fdt/`, `platform/`, `dev/`, `drivers/`, `diag/console.*`, `diag/console_sink.h`, `src/util/interface.h`     | [docs/architecture.md](docs/architecture.md)       |
| Threads, user processes & locks   | `src/kernel/proc/`, `src/kernel/sched/`, `arch/trap.*`, `arch/tvec.S`, `concurrency/`, `src/uapi/`                      | [docs/arch/proc-sched.md](docs/arch/proc-sched.md) |
| VFS, MemFs & DevFs                | `src/kernel/fs/` (`filesystem.h`, `namespace.*`, `chan.*`, `open_file.*`, `memfs.*`, `devfs.*`, `vfs.*`)                | [docs/arch/fs.md](docs/arch/fs.md)                 |
| Logging, panic, backtrace & tests | `src/kernel/diag/` (`console.*`, `panic.*`, `stacktrace.*`), `src/util/format.*`, `src/kernel/test/`, `src/tests/host/` | [docs/build.md](docs/build.md)                     |
| Runtime, ABI & build tools        | `src/libc/`, `src/kernel/cxx/`, `src/user/crt/`, `CMakeLists.txt`, `cmake/`, `tools/`, `pixi.toml`                      | [docs/build.md](docs/build.md)                     |

## Hard Invariants & Gotchas

Defer per-module contracts to header comments and cross-module design to the docs above, but never violate these cross-cutting boundaries:

- **Freestanding ABI.** (Summary; authoritative rules in [docs/build.md](docs/build.md).) Compiled with `-fno-exceptions -fno-rtti -nostdlib -nostartfiles -static`. No host libc, libstdc++, libgcc, libatomic, compiler-rt, or `std::terminate` implementation. Avoid non-trivial static destructors (`atexit`/`__cxa_atexit`) and new runtime/compiler-helper dependencies. Build knobs (`SEELE_*`) are injected by `CMakeLists.txt` via `-D` with no header fallback defaults.
- **Address, memory & boot ordering.** Preserve `Paddr`/`Vaddr`/`phys_range` types and explicit ownership/lifetimes. Prefer static storage or driver arenas for permanent device objects over heap allocation. Shared kernel root PTEs freeze after `vm::k::init()`; the high-half heap is only valid after `vm::enable()`. Switching from boot context into `idle()` is one-way (boot stacks are freed there). DTB and the `platform`-owned `fdt::Tree` live for kernel lifetime; keep `fdt/` and `platform/` strictly below `drivers/` (no reverse includes).
- **Hart model & hardware limits.** Kernel indexing (`cpus[]`, locks, boot stacks) uses dense `cpuid` stored in `tp` (coldboot hart = `cpuid 0`, arbitrary hardware `boot_hartid`), never sparse `hartid`. There is currently no cross-hart TLB shootdown and no floating-point register context save/restore: code that changes live mappings visible to other harts, or uses FP in kernel/user context, must address these first.
- **Concurrency & output locking.** Never sleep, yield, or schedule while holding a spinlock. Verify concurrency contracts before changing shared state, interrupts, page tables, or secondary hart launch (`sbi::hart_start`). Kernel log output lock order is `console` -> `console::Sink` (UART); interactive `dev::CharDevice` writes take `Mutex` -> device spinlock (releasing the spinlock before sleeping), UART IRQs take only the device spinlock, and panic switches to lockless polling.

## Environment, Commands & Formatting (Pixi-First)

All commands run from the repository root via Pixi ([pixi.toml](pixi.toml) is canonical). Do not invoke host-installed compilers, CMake, Ninja, `clang-format`, `pnpm`, or QEMU, hardcode `.pixi/envs/.../bin` paths, or install duplicate dependencies; prefer a Pixi task, otherwise use the direct tool fallback below.

| Goal                              | Command                             | Notes                                                                                                                                                                            |
| --------------------------------- | ----------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Install workspace dependencies    | `pixi install`                      | Consumes `https://prefix.dev/seele-official/seele-os-toolchain`                                                                                                                  |
| Install Node/TS script deps       | `pixi run setup`                    | Runs `pnpm install`                                                                                                                                                              |
| Configure CMake                   | `pixi run configure`                | `[buildDir] [preset]` (default `build qemu-virt`); skips if cache exists, so a different preset on an existing dir is silently ignored (use another `buildDir` or `clean` first) |
| Build target                      | `pixi run build`                    | `[buildDir] [preset]` (default `build qemu-virt`); runs `configure`                                                                                                              |
| Run all tests (host + kernel)     | `pixi run test`                     | Runs `test-host` then `test-kernel`                                                                                                                                              |
| Run host unit tests only          | `pixi run test-host`                | `[filter] [buildDir]` (default `* build-host`); GoogleTest + ASan/UBSan                                                                                                          |
| Run in-kernel KTest in QEMU only  | `pixi run test-kernel`              | `[harts] [filter] [buildDir]` (default `4 all build-test`); filter is `all`, an exact suite, or `suite.case`; auto-builds                                                        |
| Run formatting & pre-commit       | `pixi run format`                   | Runs `pre-commit run --all-files` (tracked files)                                                                                                                                |
| Boot QEMU (1 hart / 4 harts)      | `pixi run qemu` / `pixi run qemu 4` | `[harts] [buildDir]` (default `1 build`)                                                                                                                                         |
| Boot QEMU from another build dir  | `pixi run qemu 1 build-alt`         | Auto-runs `setup`, `build`, `disk`                                                                                                                                               |
| Regenerate 1 MiB virtio test disk | `pixi run disk`                     | `[buildDir]` (default `build`); overwrites `disk.img`                                                                                                                            |
| Remove a build directory          | `pixi run clean <buildDir>`         | Runs `rm -rf`; never pass repo root or user dirs                                                                                                                                 |

- **Direct tool fallback.** Use `pixi run <tool> ...` only when no task covers the operation—for example, configuring a Debug build or changing existing CMake cache options:

    ```bash
    pixi run cmake --preset qemu-virt -B build-debug -DCMAKE_BUILD_TYPE=Debug
    pixi run build build-debug
    ```

- **Task side effects & dependencies.** `qemu` and `test-kernel` already run `setup`/`build`/`disk`, and `test-host` runs `build`; no need to run them first. `disk`, `qemu`, and `test-kernel` all overwrite `<buildDir>/disk.img`.
- **Toolchain boundary.** `toolchain/` is a separate repo (`seele-toolchain`). Do not edit `toolchain/`, upgrade dependencies, or rewrite lockfiles for normal kernel work. Diagnose environment issues via [docs/build.md](docs/build.md) and report missing prerequisites honestly.
- **Formatting & pre-commit.**
    - Formatting goes through pre-commit only: `pixi run format` for tracked files, `pixi run pre-commit run --files <files>` for new untracked files (do not stage them just to make `--all-files` see them). Do not run `clang-format` on hand-picked files or invent formatting scripts.
    - Hook coverage ([.pre-commit-config.yaml](.pre-commit-config.yaml)): general file hygiene, C/C++ (`clang-format` from the Pixi env), and Prettier (`.ts`, `.md`, `.json`, `.yaml`/`.yml`).
    - Auto-fixing hooks exit non-zero after edits: inspect the diff and re-run until clean. Never bypass failing hooks. If a full run touches unrelated files, discard those unrelated formatting edits while preserving pre-existing user changes.

## Verification & Handoff

Never treat a clean build as proof of correctness. Match verification to what changed (all tools via `pixi run`):

| Change Type                                                   | Required Verification                                                                                                                                                                                       |
| ------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Kernel code                                                   | `pixi run build` + `pixi run test` (or targeted `test-host`/`test-kernel`) + interactive QEMU shell check when shell/boot path is touched (if you cannot drive the serial console, report it as unverified) |
| Host-testable logic / host tests                              | `pixi run test-host` (ASan/UBSan/LSan)                                                                                                                                                                      |
| ABI, `src/libc/`, `src/kernel/cxx/`, `src/user/crt/`, runtime | Release & Debug builds + `pixi run riscv64-unknown-elf-nm -u <dir>/kernel.elf <dir>/user/*.elf` (expect no output) per [docs/build.md](docs/build.md)                                                       |
| Struct layout, page table, boot stack                         | Add/update layout & offset `static_assert`s + Debug build + `pixi run test-kernel` / QEMU run                                                                                                               |
| Multi-hart / shared state / locks                             | `pixi run test-kernel` (4 harts) and/or multi-hart boot (`pixi run qemu 4`)                                                                                                                                 |
| Docs-only                                                     | Skip kernel rebuild; check referenced tasks/args against `pixi.toml`, paths & relative links exist + Prettier + `git diff --check`                                                                          |

- **QEMU shutdown hygiene.** Exit with the shell's `poweroff` command. `-serial stdio -monitor none` disables `Ctrl-A X`, and `Ctrl-C` in the shell only cancels the current input line; if `poweroff` is unavailable (e.g. the kernel hung), terminate only the specific QEMU process you launched; never bulk-kill unrelated QEMU instances.
- **Final handoff.** Review the full diff and run `git diff --check`. Summarize what changed, which checks actually ran (including any failures), and what remains unverified—never claim checks you did not run.
