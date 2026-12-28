cmake_minimum_required(VERSION 3.22)
project(westward_recomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(WW_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH "Generated lifted C directory")
set(WW_ASSETS "" CACHE PATH "Path to Westward retail Windows directory for host tests")

file(GLOB WW_LIFTED_TUS "${WW_GEN_DIR}/exe/recomp_*.c")
list(SORT WW_LIFTED_TUS)

set(WW_RUNTIME_SRCS
    runtime/dispatch.c
    runtime/ww_vfs.c
    runtime/win32_core.c
    runtime/ww_gdi.c
    runtime/ww_gapidraw.c
    runtime/ww_bass.c
    runtime/ww_zlib.c
    runtime/ww_hooks.c
)

add_library(ww_core STATIC
    ${WW_LIFTED_TUS}
    ${WW_RUNTIME_SRCS}
)

target_include_directories(ww_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${WW_GEN_DIR}"
    "${WW_GEN_DIR}/exe"
)

target_compile_options(ww_core PRIVATE
    -O3
    -fomit-frame-pointer
    -fno-strict-aliasing
    -Wno-unused-variable
    -Wno-unused-label
    -Wno-unused-function
    -Wno-unused-but-set-variable
    -Wno-implicit-function-declaration
    -Wno-int-conversion
)

option(WW_BUILD_ANDROID_APK "Build Android JNI shared library" OFF)

if(WW_BUILD_ANDROID_APK OR CMAKE_ANDROID_NDK)
    target_compile_definitions(ww_core PUBLIC WW_ANDROID_APP=1)
    add_library(westward SHARED
        android/app/src/main/cpp/android_main.c
    )
    target_link_libraries(westward PRIVATE
        ww_core
        z
        android
        EGL
        GLESv2
        log
        m
        dl
    )
else()
    find_library(WW_JPEG_LIB jpeg)
    if(WW_JPEG_LIB)
        target_compile_definitions(ww_core PRIVATE WW_HAVE_LIBJPEG=1)
        target_link_libraries(ww_core PUBLIC ${WW_JPEG_LIB})
    endif()
    target_link_libraries(ww_core PUBLIC z m dl pthread)

    enable_testing()
    add_executable(westward_host tests/host.c)
    target_link_libraries(westward_host PRIVATE ww_core z m dl pthread)

    if(WW_ASSETS)
        add_test(NAME ww_boot_and_render
            COMMAND westward_host --assets "${WW_ASSETS}" --image "${WW_GEN_DIR}/exe/image.bin" --save "${CMAKE_BINARY_DIR}/test_saves" --frames 1950)
        add_test(NAME ww_gameplay_click
            COMMAND westward_host --assets "${WW_ASSETS}" --image "${WW_GEN_DIR}/exe/image.bin" --save "${CMAKE_BINARY_DIR}/test_saves" --frames 2650 --click-new)
        add_test(NAME ww_touch_tap
            COMMAND westward_host --assets "${WW_ASSETS}" --image "${WW_GEN_DIR}/exe/image.bin" --save "${CMAKE_BINARY_DIR}/test_saves" --frames 2700 --touch-tap)
    endif()
endif()
