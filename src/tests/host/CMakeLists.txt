find_package(GTest CONFIG REQUIRED)
find_path(LIBFDT_INCLUDE_DIR NAMES libfdt.h REQUIRED)
find_library(LIBFDT_LIBRARY NAMES fdt REQUIRED)
include(GoogleTest)
include(FatFs)

add_executable(seele_host_tests
    "${PROJECT_SOURCE_DIR}/src/kernel/dev/block_device.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/dev/gpt.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/drivers/virtio/virtqueue.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fdt/fdt.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/chan.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/devfs.cc"
    ${SEELE_FATFS_SOURCES}
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/fatfs/fatfs.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/memfs.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/namespace.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/open_file.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/mm/buddy.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/proc/elf_format.cc"
    addr_test.cc
    ascii_test.cc
    block_device_test.cc
    buddy_test.cc
    elf_test.cc
    fatfs_test.cc
    fdt_test.cc
    fixed_string_test.cc
    format_test.cc
    fs_test.cc
    gpt_test.cc
    interface_test.cc
    list_test.cc
    path_test.cc
    platform_fdt_test.cc
    pointer_tag_pair_test.cc
    range_set_test.cc
    rbtree_test.cc
    ref_ptr_test.cc
    reflection_test.cc
    result_test.cc
    sv39_test.cc
    unique_ptr_test.cc
    unique_resource_test.cc
    virtqueue_test.cc
)
set_target_properties(seele_host_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
target_include_directories(seele_host_tests PRIVATE
    "${PROJECT_SOURCE_DIR}/src/kernel"
    "${PROJECT_SOURCE_DIR}/src"
    ${SEELE_FATFS_INCLUDE_DIRS}
)
target_include_directories(seele_host_tests SYSTEM PRIVATE
    "${LIBFDT_INCLUDE_DIR}"
)
target_compile_definitions(seele_host_tests PRIVATE
    SEELE_HOST=1
    SEELE_MAX_BLOCK_DEVICES=8
    SEELE_FDT_MAX_DEPTH=32
    SEELE_LOG_LEVEL=0
)
target_compile_options(seele_host_tests PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-freflection>
    -O1
    -g
    -fno-omit-frame-pointer
    -fsanitize=address,undefined
    -fno-sanitize-recover=all
    -Wall
    -Wextra
    -Wpedantic
)
target_link_options(seele_host_tests PRIVATE
    -fsanitize=address,undefined
)
target_link_libraries(seele_host_tests PRIVATE
    GTest::gtest_main
    "${LIBFDT_LIBRARY}"
)

gtest_discover_tests(seele_host_tests)
