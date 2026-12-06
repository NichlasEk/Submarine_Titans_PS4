cmake_minimum_required(VERSION 3.16)
project(st_recomp C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

file(GLOB RECOMP_CHUNKS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/generated/chunk_*.c")

set(RECOMP_COMMON_SOURCES
    runtime/main.c
    runtime/recomp_runtime.c
    runtime/recomp_win32.c
    runtime/recomp_win32_sc.c
    runtime/recomp_win32_st.c
    runtime/recomp_com.c
    generated/dispatch.c
    ${RECOMP_CHUNKS}
)

if(CMAKE_CROSSCOMPILING)
    add_executable(st_recomp
        ${RECOMP_COMMON_SOURCES}
        hal/hal_ps4_vk.c
    )

    target_include_directories(st_recomp PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/hal"
        "${CMAKE_CURRENT_SOURCE_DIR}/generated"
        "${CMAKE_CURRENT_BINARY_DIR}"
    )

    target_compile_options(st_recomp PRIVATE
        -O1
        -Wno-unused-label
        -Wno-unused-variable
        -Wno-unused-parameter
    )
    set_source_files_properties(
        hal/hal_ps4_vk.c
        runtime/recomp_com.c
        runtime/recomp_runtime.c
        runtime/recomp_win32.c
        runtime/recomp_win32_sc.c
        runtime/recomp_win32_st.c
        PROPERTIES COMPILE_OPTIONS "-O2"
    )

    target_link_options(st_recomp PRIVATE
        -fuse-ld=lld
        -nostdlib
        "-Wl,-pie,--eh-frame-hdr,-z,max-page-size=0x4000"
        "-Wl,--script=${OO_PS4_TOOLCHAIN}/link.x"
        "-L${OO_PS4_TOOLCHAIN}/lib"
        "${OO_PS4_TOOLCHAIN}/lib/crt1.o"
    )

    target_link_libraries(st_recomp PRIVATE
        SceVideoOut
        SceAudioOut
        ScePad
        SceUserService
        SceSystemService
        c kernel
    )

    set_target_properties(st_recomp PROPERTIES SUFFIX ".elf")
else()
    find_package(SDL2 REQUIRED)

    add_executable(st_recomp
        ${RECOMP_COMMON_SOURCES}
        hal/hal_wayland.c
    )

    target_include_directories(st_recomp PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/hal"
        "${CMAKE_CURRENT_SOURCE_DIR}/generated"
        ${SDL2_INCLUDE_DIRS}
    )

    target_compile_options(st_recomp PRIVATE
        -O1
        -Wno-unused-label
        -Wno-unused-variable
        -Wno-unused-parameter
    )
    set_source_files_properties(
        hal/hal_ps4_vk.c
        runtime/recomp_com.c
        runtime/recomp_runtime.c
        runtime/recomp_win32.c
        runtime/recomp_win32_sc.c
        runtime/recomp_win32_st.c
        PROPERTIES COMPILE_OPTIONS "-O2"
    )

    target_link_libraries(st_recomp PRIVATE SDL2::SDL2 m pthread)
endif()
