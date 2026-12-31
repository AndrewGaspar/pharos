cmake_minimum_required(VERSION 3.24)
project(pharos LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

set(DLSS_SDK ${CMAKE_SOURCE_DIR}/third_party/DLSS-310.9.16 CACHE PATH "NVIDIA DLSS SDK root")
# AMD FidelityFX SDK (MIT; scripts/fetch-deps): FSR 3.1 host code (upscaler, frame interpolation, optical
# flow) and HLSL (src/fsr).
set(FFX_SDK ${CMAKE_SOURCE_DIR}/third_party/FidelityFX-SDK-1.1.4/sdk CACHE PATH "AMD FidelityFX SDK sdk/ directory")
if(NOT EXISTS "${FFX_SDK}/src/components/opticalflow/ffx_opticalflow.cpp")
  message(FATAL_ERROR "FidelityFX SDK not found at ${FFX_SDK}: run scripts/fetch-deps")
endif()
set(FFX_HOST_SOURCES
  ${FFX_SDK}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp
  ${FFX_SDK}/src/components/frameinterpolation/ffx_frameinterpolation.cpp
  ${FFX_SDK}/src/components/opticalflow/ffx_opticalflow.cpp
  ${FFX_SDK}/src/shared/ffx_object_management.cpp
  ${FFX_SDK}/src/shared/ffx_assert.cpp)
# The SDK's code as it is: its own include paths, <bit> and <cstring> (std::popcount, memset: MSVC gets
# them implicitly), no warnings. And <math.h>, whose `using std::abs` gives the global abs() its float
# overload, as MSVC's headers do: with <cmath> alone, MinGW's abs(float) is the C abs(int), and the
# SDK's host lanczos2() (upscaler and frame interpolation) wrote 1.0 into the Lanczos LUT for every
# x < 1, which blurred the history on AMD GPUs, the only ones given the LUT (docs/FSR.md, "The Lanczos LUT").
set_source_files_properties(${FFX_HOST_SOURCES} PROPERTIES
  INCLUDE_DIRECTORIES "${FFX_SDK}/include/FidelityFX/host;${FFX_SDK}/src/shared;${FFX_SDK}/src/components/fsr3upscaler;${FFX_SDK}/src/components/frameinterpolation;${FFX_SDK}/src/components/opticalflow"
  COMPILE_OPTIONS "-include;bit;-include;cstring;-include;math.h;-w")
# Its HLSL, embedded for the build's precompile and the runtime (src/fsr/hlsl.cpp).
file(GLOB_RECURSE FFX_HLSL_INPUTS CONFIGURE_DEPENDS
  ${FFX_SDK}/include/FidelityFX/gpu/*.h ${FFX_SDK}/src/backends/dx12/shaders/fsr3upscaler/*.hlsl
  ${FFX_SDK}/src/backends/dx12/shaders/frameinterpolation/*.hlsl ${FFX_SDK}/src/backends/dx12/shaders/opticalflow/*.hlsl)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/generated/fsr_hlsl.inc
  COMMAND ${CMAKE_COMMAND} -DSDK=${FFX_SDK} -DOUT=${CMAKE_BINARY_DIR}/generated/fsr_hlsl.inc
          -P ${CMAKE_SOURCE_DIR}/cmake/embed_fsr_hlsl.cmake
  DEPENDS ${CMAKE_SOURCE_DIR}/cmake/embed_fsr_hlsl.cmake ${FFX_HLSL_INPUTS}
  COMMENT "Embedding the FidelityFX FSR 3.1 HLSL (upscaler, frame interpolation, optical flow)")
set_source_files_properties(src/fsr/hlsl.cpp PROPERTIES
  OBJECT_DEPENDS ${CMAKE_BINARY_DIR}/generated/fsr_hlsl.inc)
# FSR 3.1's D3D11 shaders, precompiled to DXBC at build time (docs/FSR.md, "Precompiled shaders"):
# fsr_precompile.exe compiles every variant the backend can request (src/fsr/hlsl.cpp, all_variants)
# with Microsoft's d3dcompiler_47.dll (scripts/fetch-deps; never packaged), run under Wine in the build's
# own prefix (build/wine-fxc). It reruns only when the exe changes: the SDK's HLSL, the patches, the
# defines or the permutation list (all in hlsl.cpp), or the tool. -DFSR_PRECOMPILE=OFF builds without
# Wine: an empty table, and every shader compiles at runtime as before.
option(FSR_PRECOMPILE "Precompile FSR 3.1's D3D11 shaders at build time (needs Wine)" ON)
set(FSR_D3DCOMPILER ${CMAKE_SOURCE_DIR}/third_party/winsdk-10.0.26100.7705/x64/d3dcompiler_47.dll CACHE FILEPATH
  "Microsoft's d3dcompiler_47.dll (x64) for the FSR shader precompile")
if(FSR_PRECOMPILE)
  find_program(WINE_EXECUTABLE wine)
  if(NOT WINE_EXECUTABLE)
    message(FATAL_ERROR "Wine not found: the build precompiles FSR's shaders under Wine (install wine, or -DFSR_PRECOMPILE=OFF)")
  endif()
  if(NOT EXISTS "${FSR_D3DCOMPILER}")
    message(FATAL_ERROR "${FSR_D3DCOMPILER} not found: run scripts/fetch-deps (or -DFSR_PRECOMPILE=OFF)")
  endif()
  add_executable(fsr_precompile EXCLUDE_FROM_ALL src/fsr/precompile_main.cpp src/fsr/hlsl.cpp
    ${CMAKE_BINARY_DIR}/generated/fsr_hlsl.inc)
  target_include_directories(fsr_precompile PRIVATE src ${FFX_SDK}/include ${CMAKE_BINARY_DIR}/generated)
  target_compile_definitions(fsr_precompile PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE FFX_GCC)
  target_link_options(fsr_precompile PRIVATE -static -municode)
  target_link_libraries(fsr_precompile PRIVATE version)
  add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/generated/fsr_dxbc.inc
    COMMAND bash ${CMAKE_SOURCE_DIR}/cmake/fsr_precompile.sh ${WINE_EXECUTABLE} ${CMAKE_BINARY_DIR}/wine-fxc
            $<TARGET_FILE:fsr_precompile> ${FSR_D3DCOMPILER} ${CMAKE_BINARY_DIR}/generated/fsr_dxbc.inc
    DEPENDS fsr_precompile ${CMAKE_SOURCE_DIR}/cmake/fsr_precompile.sh ${FSR_D3DCOMPILER}
    COMMENT "Precompiling FSR 3.1's D3D11 shaders (Microsoft's d3dcompiler_47 under Wine)" VERBATIM)
else()
  file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/generated/fsr_dxbc.inc CONTENT
    "// FSR_PRECOMPILE=OFF: no precompiled shaders.\nstatic const Precompiled kPrecompiled[] = {{0, 0, 0, false, false, nullptr, 0}};\nstatic const char kPrecompiledCompiler[] = \"\";\n")
endif()
# The table, compiled once and linked into every D3D11 target.
add_library(fsr_dxbc OBJECT src/fsr/precompiled.cpp ${CMAKE_BINARY_DIR}/generated/fsr_dxbc.inc)
target_include_directories(fsr_dxbc PRIVATE src ${CMAKE_BINARY_DIR}/generated)
# Data only: without -g0, GCC's debug info repeats every blob (DW_AT_const_value), doubling the cost.
target_compile_options(fsr_dxbc PRIVATE -g0)
set_source_files_properties(src/fsr/precompiled.cpp PROPERTIES
  OBJECT_DEPENDS ${CMAKE_BINARY_DIR}/generated/fsr_dxbc.inc)

# d3d11.dll proxy: loaded from the game directory, forwards to the system d3d11 (DXVK under Proton).
set(D3D11_RENDER_SOURCES
  src/core/d3d11_forward.cpp
  src/core/last_step.cpp
  src/core/log.cpp
  src/core/lab.cpp
  src/core/hook.cpp
  src/core/vtidx.cpp
  src/core/shaders.cpp
  src/core/cbshadow.cpp
  src/core/config.cpp
  src/core/latency.cpp
  src/core/waits.cpp
  src/core/iat.cpp
  src/core/dump.cpp
  src/core/mapstats.cpp
  src/reflex/reflex.cpp
  src/fg/camera.cpp
  src/fg/color.cpp
  src/fg/color_space.cpp
  src/fg/fg.cpp
  src/fg/fg_d3d12.cpp
  src/fg/startup_watch.cpp
  src/fg/device_gate.cpp
  src/fg/vk_device_ext.cpp
  src/core/ctxhooks.cpp
  src/rig/occlusion.cpp
  src/rig/capture.cpp
  src/rig/local_lights.cpp
  src/rig/optical_gi/gather.cpp
  src/rig/optical_gi/pages.cpp
  src/rig/optical_gi/frame.cpp
  src/rig/optical_gi/freshness.cpp
  src/rig/gi_consumer.cpp
  src/rig/clouds.cpp
  src/rig/projection.cpp
  src/stereo/record.cpp
  src/stereo/stereo.cpp
  src/core/shown_display.cpp
  src/stereo/camera.cpp
  src/stereo/marker_history.cpp
  src/stereo/markers.cpp
  src/world/marker_targets.cpp
  src/stereo/system_cursor.cpp
  src/stereo/cursor.cpp
  src/stereo/temporal.cpp
  src/core/hyprland.cpp
  src/core/unix_env.cpp
  src/core/quiver.cpp
  src/core/frame_metrics.cpp
  src/core/screen.cpp
  src/core/display.cpp
  src/dlss/ngx.cpp
  src/dlss/kernels.cpp
  src/dlss/particle_sampling.cpp
  src/world/lodpatch.cpp
  src/dlss/upscaler.cpp
  src/dlss/render_scale.cpp
  src/fsr/fsr.cpp
  src/fsr/shaders.cpp
  src/fsr/hlsl.cpp
  ${CMAKE_BINARY_DIR}/generated/fsr_hlsl.inc
  $<TARGET_OBJECTS:fsr_dxbc>
  ${FFX_HOST_SOURCES}
  src/trace/bloom_probe.cpp
  src/trace/trace.cpp
  src/trace/ui_dump.cpp
  src/proxy.cpp
  src/d3d11.def)
add_library(aco_d3d11 SHARED ${D3D11_RENDER_SOURCES}
  src/core/content_loader.cpp
  src/core/tlsext.cpp
  src/core/memtool.cpp
  src/world/world.cpp
  src/world/job_tap.cpp
  src/head/camera.cpp
  src/stereo/eye_width.cpp
  src/head/viewer.cpp
  src/xr/eye_source.cpp
  src/xr/runtime.cpp
  src/xr/session.cpp
  src/world/rig_visibility.cpp
  src/world/rig_water_visibility.cpp
  src/world/rig_shadow_visibility.cpp
  src/world/rig_streaming.cpp
  src/world/npc.cpp
  src/world/npc_units.cpp
  src/world/teleport.cpp
  src/core/framedump.cpp
  src/core/peek.cpp
  src/cloth/cloth.cpp)
function(add_stereo_splash target bitmap)
  set(splash_bitmap "${CMAKE_CURRENT_SOURCE_DIR}/${bitmap}")
  set(resource "${CMAKE_CURRENT_BINARY_DIR}/${target}_splash.rc")
  configure_file(src/core/startup_splash.rc.in "${resource}" @ONLY)
  set_source_files_properties("${resource}" PROPERTIES OBJECT_DEPENDS "${splash_bitmap}")
  target_sources(${target} PRIVATE src/core/startup_splash.cpp "${resource}")
endfunction()
add_stereo_splash(aco_d3d11 src/core/art/origins_splash_stereo.bmp)
# DLSS 5 behind Pharos's upscaler (docs/DLSS5.md): an experiment. scripts/package refuses a build that has it; scripts/package-dlss5 makes the test version.
option(PHAROS_NEURAL "Experiment: DLSS 5 in Pharos; only in the test version" OFF)
if(PHAROS_NEURAL)
  target_sources(aco_d3d11 PRIVATE src/neural/pass.cpp src/neural/pairs.cpp src/neural/bridge.cpp)
  target_compile_definitions(aco_d3d11 PRIVATE PHAROS_NEURAL)
endif()
set(VULKAN_HEADERS ${CMAKE_SOURCE_DIR}/third_party/Vulkan-Headers-1.4.329 CACHE PATH "Khronos Vulkan-Headers root")
function(configure_d3d11_renderer target)
  set_target_properties(${target} PROPERTIES OUTPUT_NAME d3d11 PREFIX "")
  target_include_directories(${target} PRIVATE src ${DLSS_SDK}/include ${VULKAN_HEADERS}/include ${FFX_SDK}/include
    ${CMAKE_BINARY_DIR}/generated)
  target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1 FFX_GCC)
  target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wno-unknown-pragmas;-fno-strict-aliasing>")
  target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup)
  target_link_libraries(${target} PRIVATE dxguid uuid ole32 shell32 advapi32 ws2_32)
endfunction()
configure_d3d11_renderer(aco_d3d11)
set(OPENXR_SDK ${CMAKE_SOURCE_DIR}/third_party/OpenXR-SDK-1.1.49 CACHE PATH "Khronos OpenXR-SDK root (headers)")
target_include_directories(aco_d3d11 PRIVATE ${OPENXR_SDK}/include)

# A port's version comes from its Quiver manifest, dist/ports/<manifest>.toml (the first
# `version = "..."` line), as PORT_VERSION: the log banner can't fall behind a release. Editing the
# manifest re-runs CMake.
function(port_version target manifest)
  set(path "${CMAKE_CURRENT_SOURCE_DIR}/dist/ports/${manifest}.toml")
  file(STRINGS "${path}" lines REGEX "^version *= *\"[^\"]+\"")
  if(NOT lines)
    message(FATAL_ERROR "${path}: no version = \"...\" line")
  endif()
  list(GET lines 0 line)
  string(REGEX REPLACE "^version *= *\"([^\"]+)\".*" "\\1" version "${line}")
  target_compile_definitions(${target} PRIVATE PORT_VERSION="${version}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
endfunction()

# Build each port explicitly. The default package is still Origins.
function(add_anvil_port name executable proxy)
  add_library(${name} SHARED EXCLUDE_FROM_ALL src/ports/common.cpp src/core/log.cpp
    src/core/hook.cpp src/dlss/ngx.cpp ${ARGN})
  set_target_properties(${name} PROPERTIES OUTPUT_NAME ${proxy} PREFIX ""
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/${name}"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/${name}/lib")
  target_include_directories(${name} PRIVATE src ${DLSS_SDK}/include)
  target_compile_definitions(${name} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
    __USE_MINGW_ANSI_STDIO=1 PORT_NAME="${name}" PORT_EXE=L"${executable}")
  target_compile_options(${name} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wno-unknown-pragmas>")
  target_link_options(${name} PRIVATE -static -static-libgcc -static-libstdc++)
  target_link_libraries(${name} PRIVATE dxguid uuid advapi32)
endfunction()
add_library(aegis SHARED EXCLUDE_FROM_ALL ${D3D11_RENDER_SOURCES} src/ports/common.cpp)
configure_d3d11_renderer(aegis)
add_stereo_splash(aegis src/ports/art/odyssey_splash_stereo.bmp)
target_compile_definitions(aegis PRIVATE AEGIS_ODYSSEY PORT_NAME="aegis" PORT_EXE=L"ACOdyssey")
port_version(aegis aegis)
target_sources(aegis PRIVATE src/world/walk_to.cpp src/world/odyssey_navigation.cpp
  src/world/odyssey_path.cpp src/world/odyssey_key_queue.cpp src/world/map_touch.cpp src/world/fov_touch.cpp src/world/portrait_shadows.cpp src/world/dialogue.cpp src/world/dialog_pan.cpp src/world/cinefill.cpp src/world/learnmore.cpp src/world/station.cpp src/world/climb.cpp src/world/stick_run.cpp
  src/world/loading_hint.cpp src/world/loadscreen.cpp src/world/key_prompts.cpp
  src/core/vswap.cpp src/core/memtool.cpp src/core/framedump.cpp src/ui/canvas.cpp src/ui/cards.cpp src/ui/learnmore.cpp
  src/ui/hint.cpp src/ui/loadscreen.cpp)
# The menus for a phone (direction C): Yes/No dialogs, the pause menu, the tour menu.
target_sources(aegis PRIVATE src/world/menus.cpp src/world/menus_map.cpp src/world/menus_timeline.cpp src/ui/menus.cpp)
# The in-world HUD for a phone (direction C): the compass strip, the tour chip and card, the tools tray.
target_sources(aegis PRIVATE src/world/hud.cpp src/ui/hud.cpp)
# Odyssey's localised strings by id, through the game's own lookup.
target_sources(aegis PRIVATE src/world/loc.cpp)
# The touch cards' fonts (src/ui/fonts, SIL OFL 1.1), embedded as RCDATA.
set(ui_fonts "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/fonts")
configure_file(src/ui/fonts.rc.in "${CMAKE_CURRENT_BINARY_DIR}/aegis_fonts.rc" @ONLY)
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/aegis_fonts.rc" PROPERTIES OBJECT_DEPENDS
  "${ui_fonts}/BarlowSemiCondensed-Medium.ttf;${ui_fonts}/BarlowSemiCondensed-SemiBold.ttf;${ui_fonts}/NotoSans-SemiCondensedMedium.ttf")
target_sources(aegis PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/aegis_fonts.rc")
set_target_properties(aegis PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/aegis"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/aegis/lib")
add_anvil_port(aegis-probe ACOdyssey d3d11 src/ports/aegis.cpp src/ports/aegis_sr.cpp src/core/d3d11_forward.cpp src/core/vtidx.cpp src/d3d11.def)
port_version(aegis-probe aegis)
# The D3D12 AnvilNext ports: Bifrost (Valhalla) and Fanous (Mirage) share these. Each adds what is tied
# to its executable (bifrost_scale.cpp: Valhalla's option records; fanous_settings.cpp: Mirage's).
set(ANVIL12_SOURCES
  src/stereo/system_cursor.cpp
  src/world/marker_targets.cpp
  src/ports/bifrost_markers.cpp
  src/core/quiver.cpp
  src/core/frame_metrics.cpp
  src/core/hyprland.cpp
  src/core/unix_env.cpp
  src/ports/bifrost_wide.cpp
  src/fg/camera.cpp
  src/fg/color_space.cpp
  src/core/vtidx.cpp
  src/ports/bifrost_camera.cpp
  src/ports/bifrost_rate.cpp
  src/ports/bifrost_lists.cpp
  src/ports/bifrost_dual.cpp
  src/ports/bifrost_eye.cpp
  src/ports/bifrost_stereo.cpp
  src/ports/bifrost_pack.cpp
  src/ports/bifrost_guides.cpp
  src/ports/bifrost_replay.cpp
  src/ports/bifrost_composite.cpp
  src/ports/bifrost_sr.cpp
  src/ports/bifrost_backend.cpp
  src/ports/bifrost_fsr.cpp
  src/ports/bifrost_verify.cpp
  src/ports/bifrost_present.cpp
  src/ports/bifrost_scene.cpp
  src/ports/bifrost_clock.cpp
  src/ports/bifrost.cpp
  src/ports/bifrost_resources.cpp
  src/ports/bifrost_uploads.cpp
  src/ports/bifrost_slots.cpp
  src/ports/bifrost_config.cpp
  src/ports/bifrost_pacer.cpp
  src/ports/bifrost_trace.cpp
  src/ports/bifrost_timing.cpp
  src/ports/bifrost.def)
add_anvil_port(bifrost ACValhalla d3d12 ${ANVIL12_SOURCES} src/ports/bifrost_scale.cpp)
target_link_libraries(bifrost PRIVATE ws2_32 shell32 ole32)
add_stereo_splash(bifrost src/ports/art/valhalla_splash_stereo.bmp)
target_compile_definitions(bifrost PRIVATE BIFROST_VALHALLA PORT_WNAME=L"bifrost")
# FSR 3.1 through the FidelityFX API (its C headers; AMD's signed amd_fidelityfx_dx12.dll is loaded at
# runtime and copied into the package by scripts/package-port). scripts/fetch-deps fetches both.
set(FFX_API_DX12 ${CMAKE_SOURCE_DIR}/third_party/FidelityFX-SDK-1.1.4-dx12 CACHE PATH "FidelityFX API (headers, signed DX12 DLL)")
if(NOT EXISTS "${FFX_API_DX12}/ffx-api/include/ffx_api/ffx_api.h")
  message(WARNING "FidelityFX API not found at ${FFX_API_DX12}: run scripts/fetch-deps (the bifrost target needs it)")
endif()
target_include_directories(bifrost SYSTEM PRIVATE ${FFX_API_DX12}/ffx-api/include)
port_version(bifrost bifrost)
# A passive Direct3D 12 probe for Shadows, Black Flag Resynced and Mirage (docs/ANVIL12_PROBE.md): forwards
# everything, logs one frame on request, lab only. Not a mod and not packaged. anvil12-probe-test is the
# Direct3D 12 program that checks it without a game (tools/lab/probe-test).
add_library(anvil12-probe SHARED EXCLUDE_FROM_ALL src/ports/anvil12_probe.cpp src/ports/anvil12_state.cpp
  src/ports/anvil12_device.cpp src/ports/anvil12_lists.cpp src/ports/anvil12_streamline.cpp src/core/log.cpp
  src/core/hook.cpp src/ports/anvil12_probe.def)
set_target_properties(anvil12-probe PROPERTIES OUTPUT_NAME d3d12 PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe/lib")
# The same with a sideways move of the game's view, off unless anvil12-probe.ini says [shift] enabled=1 (docs/ANVIL12_VIEW.md).
# The start of the shared base for a second eye in Shadows and Resynced; lab only, not a mod either.
add_library(anvil12-view SHARED EXCLUDE_FROM_ALL src/ports/anvil12_probe.cpp src/ports/anvil12_state.cpp
  src/ports/anvil12_device.cpp src/ports/anvil12_lists.cpp src/ports/anvil12_streamline.cpp src/ports/anvil12_camera.cpp
  src/ports/anvil12_shift.cpp src/ports/anvil12_rows.cpp src/ports/anvil12_times.cpp src/ports/anvil12_steps.cpp src/core/log.cpp src/core/hook.cpp src/ports/anvil12_probe.def)
set_target_properties(anvil12-view PROPERTIES OUTPUT_NAME d3d12 PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-view"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-view/lib")
target_compile_definitions(anvil12-view PRIVATE ANVIL12_VIEW)
# The shared base for a rendered second eye in Shadows and Resynced (docs/STEREO_PLAN.md). It turns on in its test program, and in Resynced in the lab.
set(ANVIL12_EYES_SOURCES src/ports/anvil12_eyes.cpp src/ports/anvil12_eyes_objects.cpp
  src/ports/anvil12_eyes_lists.cpp src/ports/anvil12_eyes_switch.cpp src/ports/anvil12_eyes_record.cpp src/ports/anvil12_eyes_interface.cpp src/ports/anvil12_eyes_dlss.cpp src/ports/anvil12_eyes_framegen.cpp src/ports/anvil12_eyes_generate.cpp src/ports/anvil12_eyes_present.cpp src/ports/anvil12_eyes_output.cpp src/ports/anvil12_eyes_tails.cpp src/ports/anvil12_eyes_lamps.cpp src/ports/anvil12_eyes_particles.cpp src/ports/anvil12_eyes_boxes.cpp src/ports/anvil12_eyes_comfort.cpp src/ports/anvil12_eyes_worldmap.cpp src/ports/anvil12_eyes_glide.cpp src/ports/anvil12_eyes_hud.cpp src/ports/bifrost_pack.cpp
  src/stereo/system_cursor.cpp src/core/hyprland.cpp src/core/unix_env.cpp src/core/shown_display.cpp src/core/quiver.cpp src/dlss/ngx.cpp src/ports/anvil12_camera.cpp src/ports/anvil12_rows.cpp src/core/log.cpp src/core/hook.cpp src/ports/anvil12_eyes.def)
add_library(anvil12-eyes SHARED EXCLUDE_FROM_ALL ${ANVIL12_EYES_SOURCES})
# The same as the mod Sternlight for Black Flag Resynced: also outside the lab, with file names and defaults of its own (scripts/package-port blackflag).
add_library(sternlight SHARED EXCLUDE_FROM_ALL ${ANVIL12_EYES_SOURCES})
set_target_properties(sternlight PROPERTIES OUTPUT_NAME d3d12 PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/sternlight"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/sternlight/lib")
target_compile_definitions(sternlight PRIVATE EYES_PACKAGE)
port_version(sternlight sternlight)
set_target_properties(anvil12-eyes PROPERTIES OUTPUT_NAME d3d12 PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-eyes"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-eyes/lib")
add_executable(anvil12-probe-test EXCLUDE_FROM_ALL tools/probe/anvil12_probe_test.cpp)
set_target_properties(anvil12-probe-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe-test")
target_link_libraries(anvil12-probe-test PRIVATE d3d12 dxgi)
add_executable(anvil12-view-test EXCLUDE_FROM_ALL tools/probe/anvil12_view_test.cpp)
set_target_properties(anvil12-view-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe-test")
target_link_libraries(anvil12-view-test PRIVATE d3d12 dxgi)
# What the hooks cost, by hand (docs/ANVIL12_PROBE.md, "What it costs").
add_executable(anvil12-cost-test EXCLUDE_FROM_ALL tools/probe/anvil12_cost_test.cpp)
set_target_properties(anvil12-cost-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe-test")
target_link_libraries(anvil12-cost-test PRIVATE d3d12 dxgi)
add_executable(anvil12-eyes-test EXCLUDE_FROM_ALL tools/probe/anvil12_eyes_test.cpp src/dlss/ngx.cpp src/core/log.cpp)
set_target_properties(anvil12-eyes-test PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-eyes-test")
target_link_libraries(anvil12-eyes-test PRIVATE d3d12 dxgi advapi32)
foreach(target anvil12-eyes sternlight)
  target_compile_definitions(${target} PRIVATE PORT_NAME="sternlight")
  target_link_libraries(${target} PRIVATE synchronization advapi32 ws2_32 user32 gdi32)
  target_include_directories(${target} PRIVATE ${DLSS_SDK}/include)
endforeach()
# A stand-in for the NVIDIA driver's NGX in that test: it blends each picture with the last one, which is what a history is.
add_library(anvil12-ngx-standin SHARED EXCLUDE_FROM_ALL tools/probe/anvil12_ngx_standin.cpp)
set_target_properties(anvil12-ngx-standin PROPERTIES OUTPUT_NAME _nvngx PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-eyes-test"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-eyes-test/lib")
target_include_directories(anvil12-ngx-standin PRIVATE ${DLSS_SDK}/include)
target_link_libraries(anvil12-ngx-standin PRIVATE d3d12)
target_include_directories(anvil12-eyes-test PRIVATE ${DLSS_SDK}/include)
add_dependencies(anvil12-eyes-test anvil12-ngx-standin)
# A stand-in for NVIDIA's Streamline in that test.
add_library(anvil12-streamline-standin SHARED EXCLUDE_FROM_ALL tools/probe/anvil12_streamline_standin.cpp)
set_target_properties(anvil12-streamline-standin PROPERTIES OUTPUT_NAME sl.interposer PREFIX ""
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe-test"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/anvil12-probe-test/lib")
add_dependencies(anvil12-probe-test anvil12-streamline-standin)
add_dependencies(anvil12-eyes-test anvil12-streamline-standin)
foreach(target anvil12-probe anvil12-view anvil12-eyes sternlight anvil12-probe-test anvil12-view-test anvil12-cost-test anvil12-eyes-test anvil12-streamline-standin anvil12-ngx-standin)
  target_include_directories(${target} PRIVATE src)
  target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
  target_compile_options(${target} PRIVATE -Wall -Wno-unknown-pragmas)
  target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
  target_link_libraries(${target} PRIVATE dxguid uuid)
endforeach()
# Fanous: Assassin's Creed Mirage (ACMirage.exe, D3D12), Valhalla's engine branch with DXIL shaders.
add_anvil_port(fanous ACMirage d3d12 ${ANVIL12_SOURCES} src/ports/fanous_settings.cpp src/ports/fanous_hdr.cpp src/ports/fanous_window.cpp src/ports/fanous_lab.cpp
               src/ports/bifrost_game_ngx.cpp src/core/iat.cpp)
target_link_libraries(fanous PRIVATE ws2_32 shell32 ole32)
target_compile_definitions(fanous PRIVATE PORT_MIRAGE PORT_WNAME=L"fanous")
target_include_directories(fanous SYSTEM PRIVATE ${FFX_API_DX12}/ffx-api/include)
port_version(fanous fanous)
# A stand-in for the game that checks Fanous's frame generation (tools/lab/fanous-fg-test); never packaged.
foreach(size "" "-4k")
  add_executable(fanous-fg-test${size} EXCLUDE_FROM_ALL tools/probe/fanous_fg_test.cpp src/dlss/ngx.cpp src/core/log.cpp)
  set_target_properties(fanous-fg-test${size} PROPERTIES OUTPUT_NAME fanous-fg-test RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/fanous-fg-test${size}")
  target_include_directories(fanous-fg-test${size} PRIVATE src ${DLSS_SDK}/include)
  target_compile_definitions(fanous-fg-test${size} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
  target_compile_options(fanous-fg-test${size} PRIVATE -Wall -Wno-unknown-pragmas)
  target_link_options(fanous-fg-test${size} PRIVATE -static -static-libgcc -static-libstdc++)
  target_link_libraries(fanous-fg-test${size} PRIVATE dxguid uuid advapi32 d3dcompiler_47)
endforeach()
target_compile_definitions(fanous-fg-test-4k PRIVATE STAND_IN_WIDTH=3840 STAND_IN_HEIGHT=2160)
# Whether DLSS-G takes one eye squeezed to half its width (tools/lab/dlssg-shape-test); never packaged.
add_executable(dlssg-shape-test EXCLUDE_FROM_ALL tools/probe/dlssg_shape_test.cpp src/dlss/ngx.cpp src/core/log.cpp)
set_target_properties(dlssg-shape-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/dlssg-shape-test")
target_include_directories(dlssg-shape-test PRIVATE src ${DLSS_SDK}/include)
target_compile_definitions(dlssg-shape-test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
target_compile_options(dlssg-shape-test PRIVATE -Wall -Wno-unknown-pragmas)
target_link_options(dlssg-shape-test PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(dlssg-shape-test PRIVATE d3d12 dxgi dxguid uuid advapi32)
# Whether DLSS 5 runs through the driver's NGX core (tools/lab/neural-test), and a stand-in for that core; never packaged.
add_executable(neural-test EXCLUDE_FROM_ALL tools/probe/neural_test.cpp src/neural/bridge.cpp src/dlss/ngx.cpp src/dlss/kernels.cpp src/core/log.cpp)
target_compile_definitions(neural-test PRIVATE NEURAL_TEST)
add_library(neural-ngx-standin SHARED EXCLUDE_FROM_ALL tools/probe/neural_ngx_standin.cpp)
set_target_properties(neural-ngx-standin PROPERTIES OUTPUT_NAME _nvngx PREFIX "" RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/neural-test")
set_target_properties(neural-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/neural-test")
foreach(target neural-test neural-ngx-standin)
  target_include_directories(${target} PRIVATE src ${DLSS_SDK}/include)
  target_compile_definitions(${target} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
  target_compile_options(${target} PRIVATE -Wall -Wno-unknown-pragmas)
  target_link_options(${target} PRIVATE -static -static-libgcc -static-libstdc++)
endforeach()
target_link_libraries(neural-test PRIVATE d3d11 d3d12 dxgi dxguid uuid advapi32)
add_dependencies(neural-test neural-ngx-standin)
# Fanous's HDR log lines on their own (tools/lab/fanous-hdr-test); never packaged.
add_executable(fanous-hdr-test EXCLUDE_FROM_ALL tools/probe/fanous_hdr_test.cpp src/ports/fanous_hdr.cpp src/core/log.cpp)
set_target_properties(fanous-hdr-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/fanous-hdr-test")
target_include_directories(fanous-hdr-test PRIVATE src)
target_compile_definitions(fanous-hdr-test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
target_compile_options(fanous-hdr-test PRIVATE -Wall -Wno-unknown-pragmas)
target_link_options(fanous-hdr-test PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(fanous-hdr-test PRIVATE dxguid uuid)
# A stand-in for the game that checks Fanous's one-eye window (tools/lab/fanous-window-test); never packaged.
add_executable(fanous-window-test EXCLUDE_FROM_ALL tools/probe/fanous_window_test.cpp)
set_target_properties(fanous-window-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/fanous-window-test")
target_compile_definitions(fanous-window-test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
target_compile_options(fanous-window-test PRIVATE -Wall -Wno-unknown-pragmas)
target_link_options(fanous-window-test PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(fanous-window-test PRIVATE dxguid uuid)
# The present thread of Bifrost and Fanous on its own: what it waits for before it lets go (tools/lab/pacer-test); never packaged.
add_executable(pacer-test EXCLUDE_FROM_ALL tools/probe/pacer_test.cpp src/ports/bifrost_pacer.cpp src/ports/bifrost_clock.cpp src/core/hook.cpp src/core/vtidx.cpp src/core/log.cpp)
set_target_properties(pacer-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/ports/pacer-test")
target_include_directories(pacer-test PRIVATE src ${DLSS_SDK}/include)
target_compile_definitions(pacer-test PRIVATE PORT_MIRAGE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE __USE_MINGW_ANSI_STDIO=1)
target_compile_options(pacer-test PRIVATE -Wall -Wno-unknown-pragmas)
target_link_options(pacer-test PRIVATE -static -static-libgcc -static-libstdc++)
target_link_libraries(pacer-test PRIVATE d3d12 dxgi dxguid uuid advapi32)
# The D3D11 AnvilNext ports share the proxy, the options file and the frame recorder
# (src/ports/anvil11*.cpp) and the SR engine (anvil11_sr.cpp); each port adds its profile (its passes and
# camera layout, src/ports/anvil11_profile.h). The log and
# options files are <name>.log and <name>.ini.
function(add_anvil11_port name executable title game)
  add_anvil_port(${name} ${executable} d3d11 src/ports/anvil11.cpp src/ports/anvil11_config.cpp src/ports/anvil11_coordinates.cpp
    src/ports/anvil11_stereo_display.cpp src/ports/anvil11_stereo.cpp src/stereo/record.cpp src/core/hyprland.cpp src/core/unix_env.cpp
    src/ports/anvil11_trace.cpp src/ports/anvil11_sr.cpp src/ports/anvil11_fg.cpp src/core/d3d11_forward.cpp
    src/ports/anvil11_hdr_runtime.cpp src/ports/anvil11_hdr_output.cpp src/ports/anvil11_hdr_filter.cpp src/ports/anvil11_hdr_scene.cpp
    src/ports/anvil11_hdr_sr_shaders.cpp src/ports/anvil11_hdr_hud.cpp src/ports/anvil11_camera.cpp
    src/ports/anvil11_hdr_compose.cpp src/ports/anvil11_hdr_stereo.cpp src/ports/anvil11_hdr_fg_capture.cpp src/world/lodpatch.cpp
    src/core/vtidx.cpp src/core/lab.cpp src/core/iat.cpp src/core/quiver.cpp src/core/frame_metrics.cpp src/core/last_step.cpp src/reflex/reflex.cpp
    src/core/waits.cpp src/dlss/kernels.cpp src/fg/camera.cpp src/fg/color.cpp src/fg/color_space.cpp src/fg/fg_d3d12.cpp src/fg/startup_watch.cpp src/fg/device_gate.cpp src/d3d11.def
    # AMD FSR 3.1 upscaling and frame generation (docs/FSR.md, "Gaslight and Lumiere").
    src/fsr/fsr.cpp src/fsr/shaders.cpp src/fsr/hlsl.cpp ${CMAKE_BINARY_DIR}/generated/fsr_hlsl.inc
    $<TARGET_OBJECTS:fsr_dxbc> ${FFX_HOST_SOURCES}
    ${ARGN})
  target_include_directories(${name} PRIVATE ${VULKAN_HEADERS}/include ${FFX_SDK}/include ${CMAKE_BINARY_DIR}/generated)
  target_compile_definitions(${name} PRIVATE ANVIL11_FG ANVIL11_STEREO_REPLAY PORT_WNAME=L"${name}" PORT_TITLE="${title}" PORT_GAME="${game}" FFX_GCC)
  target_link_libraries(${name} PRIVATE ws2_32 shell32 ole32)
  port_version(${name} ${name})
endfunction()
# Gaslight: Assassin's Creed Syndicate (D3D11): proxy, log, options, frame recorder, DLSS / FSR 3.1 SR and FG.
add_anvil11_port(gaslight ACS Gaslight "Assassin's Creed Syndicate" src/ports/gaslight_profile.cpp
  src/ports/gaslight_game.cpp src/ports/gaslight_cloth.cpp src/ports/gaslight_stereo_camera.cpp)
target_compile_definitions(gaslight PRIVATE GASLIGHT_STEREO_CAMERA_PROBE)
# Lumiere: Assassin's Creed Unity (D3D11, ACU.exe): the same, with Unity's passes and camera layout.
add_anvil11_port(lumiere ACU Lumiere "Assassin's Creed Unity" src/ports/lumiere_profile.cpp
  src/ports/lumiere_desktop.cpp src/ports/lumiere_game.cpp src/ports/lumiere_lab.cpp src/ports/gaslight_stereo_camera.cpp)
