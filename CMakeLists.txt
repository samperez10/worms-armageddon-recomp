cmake_minimum_required(VERSION 3.20)
project(worms_armageddon_recomp C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(WA_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH "Generated lifted C directory")
set(WA_ASSETS "" CACHE PATH "Path to unpacked Worms Armageddon game directory (WA.exe + DATA/)")

file(GLOB WA_LIFTED_SOURCES CONFIGURE_DEPENDS "${WA_GENERATED_DIR}/exe/*.c")
if(NOT WA_LIFTED_SOURCES)
    message(FATAL_ERROR "No lifted sources found in ${WA_GENERATED_DIR}/exe. Run tools/wa_lift.py first.")
endif()

add_library(wa_lifted STATIC ${WA_LIFTED_SOURCES})
target_include_directories(wa_lifted PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${WA_GENERATED_DIR}"
    "${WA_GENERATED_DIR}/exe"
)
target_compile_options(wa_lifted PRIVATE -O1 -Wno-unused-variable -Wno-unused-label -Wno-parentheses-equality)

set(WA_RUNTIME_SOURCES
    runtime/dispatch.c
    runtime/win32_core.c
    runtime/wa_vfs.c
    runtime/win32_ui.c
    runtime/win32_gdi.c
    runtime/wa_opengl.c
    runtime/wa_audio.c
    runtime/wa_leadtools.c
    runtime/wa_coroutine.c
    runtime/wa_net.c
)

if(ANDROID_ABI)
    add_library(wormsarmageddon SHARED
        ${WA_RUNTIME_SOURCES}
        android/app/src/main/cpp/android_main.c
    )
    target_compile_definitions(wormsarmageddon PRIVATE WA_ENABLE_MINIAUDIO=1 WA_ANDROID_APP=1)
    target_compile_options(wormsarmageddon PRIVATE -O3)
    target_include_directories(wormsarmageddon PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${WA_GENERATED_DIR}"
        "${WA_GENERATED_DIR}/exe"
    )
    target_link_libraries(wormsarmageddon PRIVATE wa_lifted android log EGL GLESv2 m dl)
else()
    add_executable(wa_host
        ${WA_RUNTIME_SOURCES}
        tests/host.c
    )
    target_include_directories(wa_host PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
        "${WA_GENERATED_DIR}"
        "${WA_GENERATED_DIR}/exe"
    )
    target_link_libraries(wa_host PRIVATE wa_lifted m pthread)

    enable_testing()
    add_test(NAME wa_net_loopback COMMAND wa_host --net-loopback WORKING_DIRECTORY "${WA_GENERATED_DIR}")
    if(WA_ASSETS)
        add_test(NAME wa_boot COMMAND wa_host --boot "${WA_ASSETS}" WORKING_DIRECTORY "${WA_GENERATED_DIR}")
        add_test(NAME wa_playtest COMMAND wa_host --playtest "${WA_ASSETS}" WORKING_DIRECTORY "${WA_GENERATED_DIR}")
        add_test(NAME wa_save_persistence COMMAND wa_host --verify-saves "${WA_ASSETS}" WORKING_DIRECTORY "${WA_GENERATED_DIR}")
        add_test(NAME wa_quit COMMAND wa_host --quit "${WA_ASSETS}" WORKING_DIRECTORY "${WA_GENERATED_DIR}")
        add_test(NAME wa_modes_smoke COMMAND wa_host --modes-smoke "${WA_ASSETS}" WORKING_DIRECTORY "${WA_GENERATED_DIR}")
    endif()
endif()
