cmake_minimum_required(VERSION 3.25)
project(seele_host_tests VERSION 0.1.0 LANGUAGES C CXX)

list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../cmake")
include(SeeleCommon)
seele_set_common_standards()

if(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
    message(FATAL_ERROR "tests/ is a host-only CMake project and cannot be cross-compiled for riscv64.")
endif()

add_library(build_options INTERFACE)
target_compile_definitions(build_options INTERFACE SEELE_HOST=1)
target_compile_options(build_options INTERFACE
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
target_link_options(build_options INTERFACE -fsanitize=address,undefined)

add_subdirectory("${SEELE_REPO_ROOT}/libs" "${CMAKE_BINARY_DIR}/libs" EXCLUDE_FROM_ALL)

find_package(GTest CONFIG REQUIRED)
find_path(LIBFDT_INCLUDE_DIR NAMES libfdt.h REQUIRED)
find_library(LIBFDT_LIBRARY NAMES fdt REQUIRED)
include(GoogleTest)
enable_testing()

add_executable(seele_host_tests
    ascii_test.cc
    block_device_test.cc
    fatfs_test.cc
    fdt_riscv_test.cc
    fdt_test.cc
    fixed_string_test.cc
    format_test.cc
    fs_test.cc
    gpt_test.cc
    interface_test.cc
    ktest_core_test.cc
    list_test.cc
    path_test.cc
    pointer_tag_pair_test.cc
    range_set_test.cc
    rbtree_test.cc
    ref_ptr_test.cc
    reflection_test.cc
    result_test.cc
    unique_ptr_test.cc
    unique_resource_test.cc
)
set_target_properties(seele_host_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
target_include_directories(seele_host_tests SYSTEM PRIVATE
    "${LIBFDT_INCLUDE_DIR}"
)
target_link_libraries(seele_host_tests PRIVATE
    build_options
    fdt
    fs
    gpt
    io
    ktest
    uapi
    util
    GTest::gtest_main
    "${LIBFDT_LIBRARY}"
)

gtest_discover_tests(seele_host_tests)
