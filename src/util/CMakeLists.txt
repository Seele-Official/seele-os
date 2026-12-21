# Header-only freestanding utilities shared by both the kernel and user programs.
add_library(seele_util INTERFACE)
target_include_directories(seele_util INTERFACE
    "${PROJECT_SOURCE_DIR}/src"
)
