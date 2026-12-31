# -----------------------------------------------------------------------------
# User-space CRT and freestanding user executables
# -----------------------------------------------------------------------------

set(SEELE_USER_LINKER_SCRIPT "${CMAKE_CURRENT_SOURCE_DIR}/linker.ld")
set(SEELE_USER_OUTPUT_DIR "${CMAKE_BINARY_DIR}/user")

find_program(SEELE_OBJCOPY NAMES riscv64-unknown-elf-objcopy REQUIRED)

add_library(user_crt STATIC
    crt/start.S
    crt/err.cc
    crt/io.cc
    crt/runtime.cc
    crt/syscall.cc
)
target_include_directories(user_crt PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
)
target_compile_definitions(user_crt PRIVATE
    $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>
)
target_link_libraries(user_crt
    PRIVATE freestanding_options
    PUBLIC util uapi libc
)

# Define a freestanding user-space executable linked against user_crt,
# plus a matching `<target>_stripped` custom target that strips debug/symbol
# sections into `<buildDir>/user/<output>.stripped.elf` for disk image packing.
function(seele_add_user_executable target)
    cmake_parse_arguments(ARG "" "OUTPUT_NAME" "SOURCES" ${ARGN})
    if(NOT ARG_OUTPUT_NAME)
        set(ARG_OUTPUT_NAME "${target}")
    endif()
    if(NOT ARG_SOURCES)
        message(FATAL_ERROR
            "seele_add_user_executable(${target}): SOURCES is required")
    endif()

    add_executable(${target} ${ARG_SOURCES})
    set_target_properties(${target} PROPERTIES
        OUTPUT_NAME "${ARG_OUTPUT_NAME}"
        SUFFIX ".elf"
        LINK_DEPENDS "${SEELE_USER_LINKER_SCRIPT}"
        RUNTIME_OUTPUT_DIRECTORY "${SEELE_USER_OUTPUT_DIR}"
    )
    target_compile_definitions(${target} PRIVATE
        $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>
    )
    target_link_options(${target} PRIVATE
        -nostdlib
        -nostartfiles
        -static
        -Wl,-T,${SEELE_USER_LINKER_SCRIPT}
        -Wl,--gc-sections
        -Wl,--build-id=none
        -Wl,--no-relax-gp
    )
    target_link_libraries(${target} PRIVATE
        freestanding_options
        user_crt
    )

    set(stripped_path "${SEELE_USER_OUTPUT_DIR}/${ARG_OUTPUT_NAME}.stripped.elf")
    # Strip debug/symbol sections for disk image packing while keeping the full
    # unstripped <buildDir>/user/<output>.elf alongside it for debugging.
    add_custom_command(
        OUTPUT "${stripped_path}"
        COMMAND "${SEELE_OBJCOPY}" --strip-all "$<TARGET_FILE:${target}>" "${stripped_path}"
        DEPENDS ${target}
        COMMENT "Stripping user ${ARG_OUTPUT_NAME} ELF for disk image"
        VERBATIM
    )
    add_custom_target(${target}_stripped
        DEPENDS "${stripped_path}"
    )
    set_target_properties(${target}_stripped PROPERTIES
        SEELE_USER_STRIPPED_DIR "${SEELE_USER_OUTPUT_DIR}"
        SEELE_USER_STRIPPED_FILE "${stripped_path}"
    )
endfunction()

seele_add_user_executable(user_init
    OUTPUT_NAME init
    SOURCES
        init/main.cc
)

seele_add_user_executable(user_sh
    OUTPUT_NAME sh
    SOURCES
        sh/main.cc
)

seele_add_user_executable(user_toolbox
    OUTPUT_NAME toolbox
    SOURCES
        toolbox/main.cc
        toolbox/applets_fs.cc
        toolbox/applets_proc.cc
)

seele_add_user_executable(user_mtdemo
    OUTPUT_NAME mtdemo
    SOURCES
        tests/mtdemo/main.cc
)

seele_add_user_executable(user_spin
    OUTPUT_NAME spin
    SOURCES
        tests/spin/main.cc
)

set(SEELE_USER_STRIPPED_TARGETS
    user_init_stripped
    user_sh_stripped
    user_toolbox_stripped
    user_mtdemo_stripped
    user_spin_stripped
)
set(SEELE_USER_STRIPPED_FILES)
foreach(stripped_target IN LISTS SEELE_USER_STRIPPED_TARGETS)
    get_target_property(stripped_file ${stripped_target} SEELE_USER_STRIPPED_FILE)
    list(APPEND SEELE_USER_STRIPPED_FILES "${stripped_file}")
endforeach()

# Marked ALL so default `cmake --build` still generates stripped ELFs for
# disk.img even though `kernel` no longer embeds or depends on them.
add_custom_target(user_bins ALL
    DEPENDS ${SEELE_USER_STRIPPED_TARGETS}
)
set_target_properties(user_bins PROPERTIES
    SEELE_USER_STRIPPED_DIR "${SEELE_USER_OUTPUT_DIR}"
    SEELE_USER_STRIPPED_FILES "${SEELE_USER_STRIPPED_FILES}"
)
