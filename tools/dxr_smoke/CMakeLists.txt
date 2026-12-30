cmake_minimum_required(VERSION 3.20)
project(NeoTS2DxrSmoke LANGUAGES CXX)

# Standalone native Direct3D 12 + DXR smoke test for the NeoTS2 native DXR work.
# Deliberately independent of NeoTS2, SDL and FreeType: it only needs the Windows SDK and DXC.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT WIN32)
    message(FATAL_ERROR "dxr_smoke is Windows-only")
endif()

add_executable(dxr_smoke main.cpp)
target_compile_definitions(dxr_smoke PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(dxr_smoke PRIVATE d3d12 dxgi dxguid)

# DXC from PATH or from the Windows SDK, the same way NeoTS2's CMakeLists.txt locates it.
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
message(STATUS "dxr_smoke: DXC = ${NEOTS2_DXC}")

execute_process(COMMAND "${NEOTS2_DXC}" --version OUTPUT_VARIABLE dxc_version OUTPUT_STRIP_TRAILING_WHITESPACE)
message(STATUS "dxr_smoke: ${dxc_version}")

set(DXIL ${CMAKE_CURRENT_BINARY_DIR}/raytracing.dxil)
add_custom_command(
    OUTPUT ${DXIL}
    COMMAND "${NEOTS2_DXC}" -nologo -T lib_6_3 -Fo "${DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/raytracing.hlsl"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/raytracing.hlsl"
    COMMENT "Compiling raytracing.hlsl -> raytracing.dxil (lib_6_3)"
)
add_custom_target(dxr_smoke_shader ALL DEPENDS ${DXIL})
add_dependencies(dxr_smoke dxr_smoke_shader)
add_custom_command(TARGET dxr_smoke POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${DXIL}" "$<TARGET_FILE_DIR:dxr_smoke>/raytracing.dxil"
)
