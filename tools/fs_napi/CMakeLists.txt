cmake_minimum_required(VERSION 3.25)
project(seele_fs_napi VERSION 0.1.0 LANGUAGES C CXX)

list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../../cmake")
include(SeeleCommon)
seele_set_common_standards()

if(CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
    message(FATAL_ERROR "tools/fs_napi is a host-only CMake project and cannot be cross-compiled for riscv64.")
endif()

# Host C++26 Node-API addon (`seele_fs_napi.node`) built with `node-addon-api`.
#
# Pure in-memory binary filesystem engine over JS Uint8Array/Buffer slices;
# zero POSIX file I/O, zero GPT logic, zero manifest business logic.
#
# Built with standard host C++26 exceptions and RTTI, and strictly WITHOUT
# ASan/UBSan so the uninstrumented `node` binary can dlopen the addon cleanly;
# the shared filesystem implementation is covered under ASan/UBSan by
# `seele_host_tests`.
find_path(NODE_API_INCLUDE_DIR
    NAMES node_api.h
    PATH_SUFFIXES node include/node
    HINTS
        ${NODE_INCLUDE_DIR}
        ENV CONDA_PREFIX
    REQUIRED
)

find_path(NODE_ADDON_API_INCLUDE_DIR
    NAMES napi.h
    PATHS "${CMAKE_CURRENT_SOURCE_DIR}/../node_modules/node-addon-api"
    NO_DEFAULT_PATH
    NO_CMAKE_FIND_ROOT_PATH
    REQUIRED
)

add_library(build_options INTERFACE)
target_compile_definitions(build_options INTERFACE SEELE_HOST=1)
target_compile_options(build_options INTERFACE
    -fPIC
    $<$<COMPILE_LANGUAGE:CXX>:-freflection>
    -O2
    -g
    -Wall
    -Wextra
    -Wpedantic
)

add_subdirectory("${SEELE_REPO_ROOT}/libs" "${CMAKE_BINARY_DIR}/libs" EXCLUDE_FROM_ALL)

add_library(seele_fs_napi SHARED addon.cc)

set_target_properties(seele_fs_napi PROPERTIES
    PREFIX ""
    SUFFIX ".node"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

target_include_directories(seele_fs_napi PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_include_directories(seele_fs_napi SYSTEM PRIVATE
    "${NODE_API_INCLUDE_DIR}"
    "${NODE_ADDON_API_INCLUDE_DIR}"
)

target_compile_definitions(seele_fs_napi PRIVATE
    NAPI_VERSION=9
    NODE_GYP_MODULE_NAME=seele_fs_napi
)

target_link_libraries(seele_fs_napi PRIVATE
    build_options
    fs
)
