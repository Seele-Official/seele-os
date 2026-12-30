set(SEELE_LINKER_SCRIPT
    "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld"
    CACHE FILEPATH "Kernel linker script")
message(STATUS "seele-os linker: ${SEELE_LINKER_SCRIPT}")

# The `riscv64-unknown-elf-gcc` pixi package provides the compiler, binutils
# and the freestanding libstdc++ headers. The kernel still provides its own
# C library, C++ ABI and heap, and does not link libstdc++/libc.
#
# boot/start.S must stay assembly: _entry runs before a stack exists and does
# the per-hart stack selection. Do not merge it into boot/start.cc: the
# compiler is free to emit a prologue for a C++ function, so "does not use the
# stack" is not a property the build can guarantee.
add_executable(kernel
    boot/start.S
    boot/start.cc
    kmain.cc
    arch/hart.cc
    arch/sbi/stubs.cc
    arch/timer.cc
    arch/trap.cc
    arch/tvec.S
    dev/block_registry.cc
    dev/char_registry.cc
    dev/power.cc
    diag/console.cc
    diag/panic.cc
    diag/stacktrace.cc
    concurrency/spinlock.cc
    concurrency/wait_queue.cc
    concurrency/latch.cc
    concurrency/mutex.cc
    concurrency/semaphore.cc
    fs/vfs.cc
    platform/early_console.cc
    platform/platform.cc
    platform/device.cc
    drivers/registry.cc
    drivers/table.cc
    drivers/irq/plic.cc
    drivers/power/sifive_test.cc
    drivers/uart/ns16550.cc
    drivers/virtio/mmio.cc
    drivers/virtio/blk.cc
    drivers/virtio/virtqueue.cc
    mm/buddy.cc
    mm/kalloc.cc
    mm/heap.cc
    mm/vm.cc
    proc/elf_format.cc
    proc/elf_loader.cc
    proc/fd_table.cc
    proc/process.cc
    proc/process_manager.cc
    proc/thread.cc
    proc/user_programs.cc
    sched/switch.S
    sched/schedule.cc
    syscall/dispatch.cc
    syscall/sys_fs.cc
    syscall/sys_io.cc
    syscall/sys_misc.cc
    syscall/sys_proc.cc
    cxx/abort.cc
    cxx/new.cc
    cxx/runtime.cc
)

if(SEELE_UBSAN)
    target_sources(kernel PRIVATE
        cxx/ubsan.cc
    )
    set_source_files_properties(
        boot/start.cc
        cxx/ubsan.cc
        diag/panic.cc
        diag/stacktrace.cc
        PROPERTIES COMPILE_OPTIONS "-fno-sanitize=undefined"
    )
endif()

if(SEELE_TESTS)
    target_sources(kernel PRIVATE
        test/block_test.cc
        test/buddy_test.cc
        test/elf_test.cc
        test/expect_panic.S
        test/ktest.cc
        test/mm_test.cc
        test/platform_test.cc
        test/proc_test.cc
        test/sv39_test.cc
        test/sync_test.cc
        test/ubsan_test.cc
        test/user_test.cc
        test/vfs_test.cc
        test/virtio_test.cc
    )
endif()

set_target_properties(kernel PROPERTIES
    OUTPUT_NAME "kernel"
    SUFFIX ".elf"
    LINK_DEPENDS "${SEELE_LINKER_SCRIPT}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

# Kernel headers are included as "arch/riscv.h" and "mm/addr.h", i.e. relative to
# the kernel source root rather than to the file doing the include.
target_include_directories(kernel PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)

# libstdc++ turns its own precondition checks on when _GLIBCXX_ASSERTIONS is
# defined; Release leaves them out, Debug pays for them. A failed check calls
# abort(), which the kernel routes to panic(). The kernel's own SEELE_ASSERT
# macros do not use this switch: they are always on.
target_compile_definitions(kernel PRIVATE
    ${SEELE_KERNEL_DEFINITIONS}
)

target_link_options(kernel PRIVATE
    -nostdlib
    -nostartfiles
    -static
    -Wl,-T,${SEELE_LINKER_SCRIPT}
    -Wl,--gc-sections
    -Wl,--build-id=none
    # Kernel does not initialize or rely on __global_pointer$; disable GP
    # relaxation while keeping call/PC-relative relaxation enabled.
    -Wl,--no-relax-gp
)

target_link_libraries(kernel PRIVATE
    build_options
    util
    uapi
    io
    gpt
    fdt
    fs
)

get_target_property(SEELE_USER_EMBED_DIR user_embeds SEELE_EMBED_DIR)
get_target_property(SEELE_USER_EMBED_FILES user_embeds SEELE_EMBED_FILES)

add_dependencies(kernel user_embeds)
set_source_files_properties(proc/user_programs.cc PROPERTIES
    COMPILE_OPTIONS "--embed-dir=${SEELE_USER_EMBED_DIR}"
    OBJECT_DEPENDS "${SEELE_USER_EMBED_FILES}"
)
