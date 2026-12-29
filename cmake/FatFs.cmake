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

set(SEELE_FATFS_INCLUDE_DIRS
    "${PROJECT_SOURCE_DIR}/src/kernel/fs/fatfs"
    "${SEELE_FATFS_SHARE_DIR}/include"
)

# Suppress warnings on unmodified upstream C sources while keeping strict
# `-Wall -Wextra -Wpedantic` on our own `fatfs.cc`.
set_source_files_properties(${SEELE_FATFS_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-w"
)
