# -----------------------------------------------------------------------------
# Shared libraries (`util`, `uapi`, `ktest`, `libc`, `io`, `gpt`, `fdt`, `fs`)
#
# Headers live directly under `libs/<name>/` (e.g. `libs/util/result.h`), so
# `${CMAKE_CURRENT_SOURCE_DIR}` is exposed as the include root for `#include
# "util/..."`, `"uapi/..."`, `"ktest/..."`, `"io/..."`, `"gpt/..."`, `"fdt/..."`,
# and `"fs/..."`. `libc` is freestanding only and exposes
# `${CMAKE_CURRENT_SOURCE_DIR}/libc` for `<string.h>`.
# -----------------------------------------------------------------------------

add_library(util INTERFACE)
target_include_directories(util INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")

add_library(uapi INTERFACE)
target_include_directories(uapi INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(uapi INTERFACE util)

add_library(ktest INTERFACE)
target_include_directories(ktest INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(ktest INTERFACE uapi util)

if(TARGET freestanding_options)
    add_library(libc STATIC libc/string.cc)
    target_include_directories(libc PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/libc")
    target_compile_options(libc PRIVATE -fno-builtin)
    target_link_libraries(libc PRIVATE freestanding_options)
endif()

add_library(io STATIC io/block_device.cc)
target_include_directories(io PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(io PUBLIC uapi util PRIVATE build_options)

add_library(gpt STATIC gpt/gpt.cc)
target_include_directories(gpt PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(gpt PUBLIC io uapi util PRIVATE build_options)

add_library(fdt STATIC fdt/fdt.cc)
target_include_directories(fdt PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(fdt PUBLIC util PRIVATE build_options)

# Locate the Pixi-installed upstream FatFs source package (`fatfs-src`).
#
# `NO_CMAKE_FIND_ROOT_PATH` is required because `cmake/riscv64-unknown-elf.cmake`
# sets `CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY`.
find_path(SEELE_FATFS_SHARE_DIR
    NAMES src/ff.c
    PATH_SUFFIXES share/fatfs
    HINTS ENV CONDA_PREFIX
    NO_CMAKE_FIND_ROOT_PATH
    REQUIRED
)

set(SEELE_FATFS_SOURCES
    "${SEELE_FATFS_SHARE_DIR}/src/ff.c"
    "${SEELE_FATFS_SHARE_DIR}/src/ffunicode.c"
)

# Suppress warnings on unmodified upstream C sources while keeping strict
# `-Wall -Wextra -Wpedantic` on our own `fatfs.cc`.
set_source_files_properties(${SEELE_FATFS_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-w"
)

if(NOT SEELE_FS_MUTEX_TARGET)
    add_library(fs_mutex_host INTERFACE)
    target_include_directories(fs_mutex_host INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/fs/host"
    )
    set(SEELE_FS_MUTEX_TARGET fs_mutex_host)
endif()

add_library(fs STATIC
    fs/chan.cc
    fs/open_file.cc
    fs/namespace.cc
    fs/memfs.cc
    fs/devfs.cc
    fs/fatfs/fatfs.cc
    ${SEELE_FATFS_SOURCES}
)
target_include_directories(fs
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/fs/fatfs"
        "${SEELE_FATFS_SHARE_DIR}/include"
)
target_link_libraries(fs
    PUBLIC io uapi util ${SEELE_FS_MUTEX_TARGET}
    PRIVATE build_options
)
