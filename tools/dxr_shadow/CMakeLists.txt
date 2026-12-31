cmake_minimum_required(VERSION 3.20)
project(NeoTS2DxrShadow LANGUAGES CXX)

# Milestone 5: hybrid ray-traced hard shadows (diagnostic) over real MeshPack geometry plus a
# controlled occluder/receiver test scene. Standalone; links only d3d12 dxgi dxguid.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "dxr_shadow is Windows-only")
endif()

add_executable(dxr_shadow main.cpp)
target_compile_definitions(dxr_shadow PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(dxr_shadow PRIVATE d3d12 dxgi dxguid)

find_program(NEOTS2_DXC dxc)
if(NOT NEOTS2_DXC)
    file(GLOB sdk_dxc "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/dxc.exe")
    list(SORT sdk_dxc ORDER DESCENDING)
    if(sdk_dxc)
        list(GET sdk_dxc 0 NEOTS2_DXC)
    endif()
endif()
if(NOT NEOTS2_DXC)
    message(FATAL_ERROR "dxc not found")
endif()

set(DXIL ${CMAKE_CURRENT_BINARY_DIR}/raytrace_shadow.dxil)
add_custom_command(OUTPUT ${DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T lib_6_3 -Fo "${DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/raytrace_shadow.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/raytrace_shadow.hlsl" COMMENT "Compiling raytrace_shadow.hlsl (lib_6_3)")
add_custom_target(dxr_shadow_shader ALL DEPENDS ${DXIL})
add_dependencies(dxr_shadow dxr_shadow_shader)
add_custom_command(TARGET dxr_shadow POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${DXIL}" "$<TARGET_FILE_DIR:dxr_shadow>/raytrace_shadow.dxil")
