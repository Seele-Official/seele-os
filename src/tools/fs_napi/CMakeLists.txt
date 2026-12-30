# Host C++26 Node-API addon (`seele_fs_napi.node`) built with `node-addon-api`.
#
# Pure in-memory binary filesystem engine over JS Uint8Array/Buffer slices;
# zero POSIX file I/O, zero GPT logic, zero manifest business logic.
#
# Built with standard host C++26 exceptions and RTTI, and strictly WITHOUT
# ASan/UBSan so the uninstrumented `node` binary can dlopen the addon cleanly;
# the shared kernel filesystem implementation is covered under ASan/UBSan by
# `seele_host_tests`.
#
# On Pixi's `host` environment (`no-default-feature = true`), Node headers
# live inside `.pixi/envs/default/include/node/`, while `napi.h` is installed
# by `pixi run setup` under `node_modules/node-addon-api/`.
find_path(NODE_API_INCLUDE_DIR
    NAMES node_api.h
    PATH_SUFFIXES node include/node
    HINTS
        ${NODE_INCLUDE_DIR}
        "${PROJECT_SOURCE_DIR}/.pixi/envs/default/include"
        ENV CONDA_PREFIX
    REQUIRED
)

find_path(NODE_ADDON_API_INCLUDE_DIR
    NAMES napi.h
    PATHS "${PROJECT_SOURCE_DIR}/node_modules/node-addon-api"
    NO_DEFAULT_PATH
    NO_CMAKE_FIND_ROOT_PATH
    REQUIRED
)

include(FatFs)

add_library(seele_fs_napi SHARED
    addon.cc
    "${PROJECT_SOURCE_DIR}/src/kernel/dev/block_device.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/chan.cc"
    ${SEELE_FATFS_SOURCES}
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/fatfs/fatfs.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/namespace.cc"
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/open_file.cc"
)

set_target_properties(seele_fs_napi PROPERTIES
    PREFIX ""
    SUFFIX ".node"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)

target_include_directories(seele_fs_napi PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/src/kernel"
    "${PROJECT_SOURCE_DIR}/src"
    ${SEELE_FATFS_INCLUDE_DIRS}
)
target_include_directories(seele_fs_napi SYSTEM PRIVATE
    "${NODE_API_INCLUDE_DIR}"
    "${NODE_ADDON_API_INCLUDE_DIR}"
)

target_compile_definitions(seele_fs_napi PRIVATE
    SEELE_HOST=1
    SEELE_MAX_BLOCK_DEVICES=8
    SEELE_LOG_LEVEL=0
    NAPI_VERSION=9
    NODE_GYP_MODULE_NAME=seele_fs_napi
)

target_compile_options(seele_fs_napi PRIVATE
    -fPIC
    $<$<COMPILE_LANGUAGE:CXX>:-freflection>
    -O2
    -g
    -Wall
    -Wextra
    -Wpedantic
)
