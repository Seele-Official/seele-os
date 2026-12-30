cmake_minimum_required(VERSION 3.25)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

project(seele_os
    VERSION 0.1.0
    LANGUAGES C CXX ASM
)

if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "riscv64")
    message(FATAL_ERROR
        "This project must be configured with the RISC-V toolchain file:\n"
        "  -DCMAKE_TOOLCHAIN_FILE=cmake/riscv64-unknown-elf.cmake")
endif()

include(SeeleCommon)
seele_set_common_standards()

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_C_FLAGS_RELEASE "-O2 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "-O2 -DNDEBUG")
set(CMAKE_ASM_FLAGS_RELEASE "-O2")

include(KernelConfig)

# RV64GC = IMAFD + C, plus Zicsr/Zifencei for CSR access and the
# standard F/D floating-point registers. The ABI is lp64d (hardware double).
set(SEELE_RISCV_ARCH   "rv64gc"  CACHE STRING "RISC-V ISA string")
set(SEELE_RISCV_ABI    "lp64d"   CACHE STRING "RISC-V ABI")
set(SEELE_RISCV_CMODEL "medany"  CACHE STRING "RISC-V code model")

add_library(freestanding_options INTERFACE)
target_compile_options(freestanding_options INTERFACE
    -march=${SEELE_RISCV_ARCH}
    -mabi=${SEELE_RISCV_ABI}
    -mcmodel=${SEELE_RISCV_CMODEL}
    $<$<COMPILE_LANGUAGE:CXX>:-freflection>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-threadsafe-statics>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-use-cxa-atexit>
    -ffreestanding
    -fno-stack-protector
    -fno-pic
    -fno-pie
    # Unwind tables are not needed for C++ (exceptions are off), but the kernel
    # does need to walk a call stack when it panics. Keeping s0 as a frame
    # pointer is what diag/stacktrace.cc reads: see kernel/diag/stacktrace.h. It costs
    # a 16-byte save area and a few instructions in every function.
    -fno-omit-frame-pointer
    -fno-asynchronous-unwind-tables
    -fno-unwind-tables
    -fno-ident
    -ffunction-sections
    -fdata-sections
    -g
    -Wall
    -Wextra
    -Wpedantic
)

message(STATUS "seele-os target: ${SEELE_RISCV_ARCH}/${SEELE_RISCV_ABI}, cmodel=${SEELE_RISCV_CMODEL}")

add_library(build_options INTERFACE)
target_link_libraries(build_options INTERFACE freestanding_options)
target_compile_definitions(build_options INTERFACE
    SEELE_KERNEL=1
    SEELE_UBSAN=${SEELE_UBSAN_VALUE}
    $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>
)
if(SEELE_UBSAN)
    target_compile_options(build_options INTERFACE
        $<$<COMPILE_LANGUAGE:C,CXX>:-fsanitize=undefined>
        $<$<COMPILE_LANGUAGE:C,CXX>:-fno-sanitize=vptr>
        $<$<COMPILE_LANGUAGE:C,CXX>:-fno-sanitize-recover=all>
    )
endif()

add_subdirectory(kernel/fs/backend)
set(SEELE_FS_MUTEX_TARGET kernel_fs_mutex)
add_subdirectory(libs)
target_link_libraries(build_options INTERFACE libc)

add_subdirectory(user)
add_subdirectory(kernel)
