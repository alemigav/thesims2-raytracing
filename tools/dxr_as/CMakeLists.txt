cmake_minimum_required(VERSION 3.20)
project(NeoTS2DxrAs LANGUAGES CXX)

# Milestone 4: static BLAS/TLAS over real MeshPack geometry with diagnostic ray queries.
# Standalone; links only d3d12 dxgi dxguid.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "dxr_as is Windows-only")
endif()

add_executable(dxr_as main.cpp)
target_compile_definitions(dxr_as PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(dxr_as PRIVATE d3d12 dxgi dxguid)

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

set(DXIL ${CMAKE_CURRENT_BINARY_DIR}/raytrace_as.dxil)
add_custom_command(OUTPUT ${DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T lib_6_3 -Fo "${DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/raytrace_as.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/raytrace_as.hlsl" COMMENT "Compiling raytrace_as.hlsl (lib_6_3)")
add_custom_target(dxr_as_shader ALL DEPENDS ${DXIL})
add_dependencies(dxr_as dxr_as_shader)
add_custom_command(TARGET dxr_as POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${DXIL}" "$<TARGET_FILE_DIR:dxr_as>/raytrace_as.dxil")
