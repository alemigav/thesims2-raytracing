cmake_minimum_required(VERSION 3.20)
project(NeoTS2DxrMesh LANGUAGES CXX)

# Native D3D12 raster ingestion test (Milestone 3): reads the .ts2m3 dump written by
# tools/mesh_ingest (real NeoTS2 MeshPack data), draws every primitive with its own exact tint,
# verifies triangle centroids against the FrameView view-projection and measures triangle winding.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "dxr_mesh is Windows-only")
endif()

add_executable(dxr_mesh main.cpp)
target_compile_definitions(dxr_mesh PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(dxr_mesh PRIVATE d3d12 dxgi dxguid)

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

set(VS_DXIL ${CMAKE_CURRENT_BINARY_DIR}/mesh_raster_vs.dxil)
set(PS_DXIL ${CMAKE_CURRENT_BINARY_DIR}/mesh_raster_ps.dxil)
add_custom_command(OUTPUT ${VS_DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T vs_6_0 -E VSMain -Fo "${VS_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/mesh_raster.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/mesh_raster.hlsl" COMMENT "Compiling mesh_raster.hlsl (VS 6_0)")
add_custom_command(OUTPUT ${PS_DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T ps_6_0 -E PSMain -Fo "${PS_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/mesh_raster.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/mesh_raster.hlsl" COMMENT "Compiling mesh_raster.hlsl (PS 6_0)")
add_custom_target(dxr_mesh_shaders ALL DEPENDS ${VS_DXIL} ${PS_DXIL})
add_dependencies(dxr_mesh dxr_mesh_shaders)
add_custom_command(TARGET dxr_mesh POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${VS_DXIL}" "$<TARGET_FILE_DIR:dxr_mesh>/mesh_raster_vs.dxil"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${PS_DXIL}" "$<TARGET_FILE_DIR:dxr_mesh>/mesh_raster_ps.dxil")
