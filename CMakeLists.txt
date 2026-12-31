cmake_minimum_required(VERSION 3.24)
project(EP1ReTraced LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# The C++ runtime linked in (also into the fetched libraries): a release needs no VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# Source paths (__FILE__, in error messages, here and in the fetched libraries) relative to the
# repository: no build machine's folders in the exe.
if(MSVC)
    file(TO_NATIVE_PATH "${CMAKE_SOURCE_DIR}/" EP1RETRACED_TRIM_PATH)
    add_compile_options("/d1trimfile:${EP1RETRACED_TRIM_PATH}")
endif()

# Vulkan headers and slangc come from the LunarG Vulkan SDK (VULKAN_SDK env var).
find_package(Vulkan 1.3 REQUIRED)
find_program(SLANGC slangc HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
FetchContent_Declare(SDL3
    URL https://github.com/libsdl-org/SDL/archive/refs/tags/release-3.4.18.tar.gz
    URL_HASH SHA256=c4b08b950bd29d83caae0ab8d884298d27046a9d30700fb42841c50992665c90
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

set(VK_BOOTSTRAP_TEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(vk_bootstrap
    URL https://github.com/charles-lunarg/vk-bootstrap/archive/refs/tags/v1.4.363.tar.gz
    URL_HASH SHA256=11927b43a5c5d64646982b273d6436d2243acaa2da8834f7ba382060431155fe
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

set(VOLK_STATIC_DEFINES VK_USE_PLATFORM_WIN32_KHR CACHE STRING "" FORCE)
FetchContent_Declare(volk
    URL https://github.com/zeux/volk/archive/refs/tags/1.4.350.tar.gz
    URL_HASH SHA256=e47c6efe5294bb03729a976b385864bba5daf46ec60f0bdea11e1d1446345f9a
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

FetchContent_Declare(VulkanMemoryAllocator
    URL https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.4.0.tar.gz
    URL_HASH SHA256=822aa850c6ce77346ae96a8a1d351d52e77e85929f35363849a0a4e638e0a2a1
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

FetchContent_Declare(imgui
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9b.tar.gz
    URL_HASH SHA256=21d8a0a565e85dce943e375db00812c2f3f0ab21f3f0f7964e364a63422d7f99
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)

FetchContent_MakeAvailable(SDL3 vk_bootstrap volk VulkanMemoryAllocator imgui)

# Dear ImGui (no CMake of its own): core + SDL3 and Vulkan backends. The Vulkan
# backend loads its functions through volk, like the rest of the renderer.
add_library(imgui STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp)
target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(imgui PUBLIC IMGUI_IMPL_VULKAN_USE_VOLK VK_NO_PROTOTYPES)
target_link_libraries(imgui PUBLIC SDL3::SDL3-static volk::volk)

# NVIDIA Streamline (DLSS SR / Frame Generation / Reflex). Fetch with tools/fetch_streamline.ps1.
set(STREAMLINE_DIR ${CMAKE_SOURCE_DIR}/external/streamline)
if(NOT EXISTS ${STREAMLINE_DIR}/include/sl.h)
    message(FATAL_ERROR "Streamline SDK not found. Run: powershell -File tools/fetch_streamline.ps1")
endif()
set(STREAMLINE_RUNTIME
    sl.interposer.dll sl.common.dll sl.dlss.dll sl.dlss_d.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll
    nvngx_dlss.dll nvngx_dlssd.dll nvngx_dlssg.dll NvLowLatencyVk.dll)

add_executable(EP1ReTraced
    src/main.cpp
    src/ep1retraced.manifest
    src/ep1retraced.rc
    src/version.cpp
    src/system_info.cpp
    src/material.cpp
    src/gpu.cpp
    src/mesh_scene.cpp
    src/renderer.cpp
    src/speed.cpp
    src/streamline.cpp
    src/swe1r.cpp
    src/swe1r_link.cpp
    src/swe1r_replay.cpp
    src/swe1r_look.cpp
    src/client_settings.cpp
    src/safe_write.cpp
    src/pad_fly.cpp
    src/level_lights.cpp
    src/pad_link.cpp
    src/win_util.cpp
    src/control.cpp
    src/video_encoder.cpp
    src/mp4_writer.cpp
    src/audio_capture.cpp
    src/recorder.cpp
    src/movie.cpp
    src/swe1r_picture_link.cpp
    src/host_window.cpp
    src/ui.cpp
    src/vma_impl.cpp)

target_compile_definitions(EP1ReTraced PRIVATE VK_NO_PROTOTYPES VK_USE_PLATFORM_WIN32_KHR NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
# The version (the last commit's date and hash): a header made at every build, rewritten only when it changes.
set(VERSION_HEADER ${CMAKE_BINARY_DIR}/generated/ep1retraced_version.h)
add_custom_target(Version
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File ${CMAKE_SOURCE_DIR}/tools/version.ps1 -Out ${VERSION_HEADER}
    BYPRODUCTS ${VERSION_HEADER}
    COMMENT "version")
add_dependencies(EP1ReTraced Version)
target_include_directories(EP1ReTraced PRIVATE ${CMAKE_BINARY_DIR}/generated)
target_include_directories(EP1ReTraced PRIVATE ${STREAMLINE_DIR}/include)
target_link_libraries(EP1ReTraced PRIVATE
    SDL3::SDL3-static
    vk-bootstrap::vk-bootstrap
    volk::volk
    GPUOpen::VulkanMemoryAllocator
    imgui
    ${STREAMLINE_DIR}/lib/x64/sl.interposer.lib
    delayimp
    bcrypt
    cabinet
    ws2_32)
# Delay-loaded so the game still starts (without DLSS) when the DLL is missing.
target_link_options(EP1ReTraced PRIVATE /DELAYLOAD:sl.interposer.dll
    /PDBALTPATH:%_PDB%) # (the .pdb by its name alone: no build machine's folders in the exe)
foreach(DLL ${STREAMLINE_RUNTIME})
    add_custom_command(TARGET EP1ReTraced POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${STREAMLINE_DIR}/bin/x64/${DLL} $<TARGET_FILE_DIR:EP1ReTraced>
        VERBATIM)
endforeach()
if(MSVC)
    target_compile_options(EP1ReTraced PRIVATE /W3 /permissive-)
endif()

# Shaders: each "output:source:entry" is compiled with slangc into <exe dir>/shaders/<output>.spv.
set(SHADER_DIR ${CMAKE_SOURCE_DIR}/shaders)
set(SHADER_ENTRIES
    pathtrace:pathtrace:main
    classic:pathtrace:classic
    temporal:denoise:temporal
    atrous:denoise:atrous
    composite:denoise:composite
    encode:denoise:encode
    meter:denoise:meter
    glareDown:denoise:glareDown
    glareBlur:denoise:glareBlur
    glareStreak:denoise:glareStreak
    sky:sky:skyView
    recordYuv8:record8:main
    recordYuv10:record10:main
    hostframe:hostframe:main
    movie:movie:main)
file(GLOB SHADER_DEPENDENCIES ${SHADER_DIR}/*.slang)
set(SHADER_OUTPUTS)
foreach(ENTRY ${SHADER_ENTRIES})
    string(REPLACE ":" ";" PARTS ${ENTRY})
    list(GET PARTS 0 NAME)
    list(GET PARTS 1 SOURCE)
    list(GET PARTS 2 ENTRY_POINT)
    set(OUTPUT $<TARGET_FILE_DIR:EP1ReTraced>/shaders/${NAME}.spv)
    add_custom_command(
        OUTPUT ${CMAKE_BINARY_DIR}/shaders/${NAME}.stamp
        COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:EP1ReTraced>/shaders
        COMMAND ${SLANGC} ${SHADER_DIR}/${SOURCE}.slang -I ${SHADER_DIR} -target spirv -profile spirv_1_6 -warnings-disable 41012
                -capability spvRayQueryKHR -entry ${ENTRY_POINT} -stage compute -O2 -o ${OUTPUT}
        COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_BINARY_DIR}/shaders/${NAME}.stamp
        DEPENDS ${SHADER_DEPENDENCIES}
        COMMENT "slangc ${SOURCE}.slang:${ENTRY_POINT}"
        VERBATIM)
    list(APPEND SHADER_OUTPUTS ${CMAKE_BINARY_DIR}/shaders/${NAME}.stamp)
endforeach()
# The path tracer again as a ray generation shader (EP1RETRACED_SER: a ray tracing pipeline, faster than the compute
# shader); EP1RETRACED_SER_NOREORDER leaves out the shader execution reordering (measured: it cost more than it saved;
# without it, the experiment's build).
add_custom_command(
    OUTPUT ${CMAKE_BINARY_DIR}/shaders/pathtraceSer.stamp
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:EP1ReTraced>/shaders
    COMMAND ${SLANGC} ${SHADER_DIR}/pathtrace.slang -I ${SHADER_DIR} -target spirv -profile spirv_1_6 -warnings-disable 41012
            -capability spvRayQueryKHR -DEP1RETRACED_SER=1 -DEP1RETRACED_SER_NOREORDER=1 -entry raygenMain -stage raygeneration -O2
            -o $<TARGET_FILE_DIR:EP1ReTraced>/shaders/pathtraceSer.spv
    COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_BINARY_DIR}/shaders/pathtraceSer.stamp
    DEPENDS ${SHADER_DEPENDENCIES}
    COMMENT "slangc pathtrace.slang:raygenMain (SER)"
    VERBATIM)
list(APPEND SHADER_OUTPUTS ${CMAKE_BINARY_DIR}/shaders/pathtraceSer.stamp)
add_custom_target(Shaders DEPENDS ${SHADER_OUTPUTS})
add_dependencies(EP1ReTraced Shaders)
