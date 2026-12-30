add_library(kernel_fs_mutex INTERFACE)
target_include_directories(kernel_fs_mutex INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../.."
)
