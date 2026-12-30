cmake_minimum_required(VERSION 3.20)
project(NeoTS2DxrProto LANGUAGES CXX)

# Native D3D12 presentation prototype on an SDL-created Win32 window (Milestone 2).
# SDL provides window/events only; D3D12 owns device, queue, DXGI swapchain, presentation.
# Standalone so the NeoTS2 build (and the SDL GPU fallback) is untouched.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "dxr_proto is Windows-only")
endif()

find_package(SDL3 CONFIG REQUIRED)

add_executable(dxr_proto main.cpp)
target_compile_definitions(dxr_proto PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(dxr_proto PRIVATE SDL3::SDL3 d3d12 dxgi dxguid)

find_program(NEOTS2_DXC dxc)
if(NOT NEOTS2_DXC)
    file(GLOB sdk_dxc "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/dxc.exe")
    list(SORT sdk_dxc ORDER DESCENDING)
    if(sdk_dxc)
        list(GET sdk_dxc 0 NEOTS2_DXC)
    endif()
endif()
if(NOT NEOTS2_DXC)
    message(FATAL_ERROR "dxc not found (Windows SDK or DXC release)")
endif()

set(VS_DXIL ${CMAKE_CURRENT_BINARY_DIR}/fullscreen_vs.dxil)
set(PS_DXIL ${CMAKE_CURRENT_BINARY_DIR}/fullscreen_ps.dxil)
add_custom_command(
    OUTPUT ${VS_DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T vs_6_0 -E VSMain -Fo "${VS_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/fullscreen.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fullscreen.hlsl"
    COMMENT "Compiling fullscreen.hlsl (VS 6_0)"
)
add_custom_command(
    OUTPUT ${PS_DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T ps_6_0 -E PSMain -Fo "${PS_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/fullscreen.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/fullscreen.hlsl"
    COMMENT "Compiling fullscreen.hlsl (PS 6_0)"
)
add_custom_target(dxr_proto_shaders ALL DEPENDS ${VS_DXIL} ${PS_DXIL})
add_dependencies(dxr_proto dxr_proto_shaders)
add_custom_command(TARGET dxr_proto POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${VS_DXIL}" "$<TARGET_FILE_DIR:dxr_proto>/fullscreen_vs.dxil"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PS_DXIL}" "$<TARGET_FILE_DIR:dxr_proto>/fullscreen_ps.dxil"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:SDL3::SDL3>" "$<TARGET_FILE_DIR:dxr_proto>"
)
