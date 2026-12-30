# Host-testable kernel-internal sources shared between `kernel/CMakeLists.txt`
# and the host GoogleTest suite.
set(SEELE_KERNEL_PORTABLE_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/dev/gpt.cc"
    "${CMAKE_CURRENT_LIST_DIR}/drivers/virtio/virtqueue.cc"
    "${CMAKE_CURRENT_LIST_DIR}/fdt/fdt.cc"
    "${CMAKE_CURRENT_LIST_DIR}/mm/buddy.cc"
    "${CMAKE_CURRENT_LIST_DIR}/proc/elf_format.cc"
)
