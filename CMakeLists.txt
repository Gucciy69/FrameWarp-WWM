cmake_minimum_required(VERSION 3.24)
project(FrameWarpStandalone LANGUAGES C CXX ASM_MASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT MSVC)
  message(FATAL_ERROR "FrameWarpStandalone requires MSVC x64 toolchain.")
endif()

# Static CRT to avoid VCRUNTIME dependencies in game folders
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# ---------------------------------------------------------------------------
# 1. Microsoft Detours static library
# ---------------------------------------------------------------------------
set(DETOURS_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/Detours/src")
add_library(detours_static STATIC
  "${DETOURS_SRC_DIR}/detours.cpp"
  "${DETOURS_SRC_DIR}/modules.cpp"
  "${DETOURS_SRC_DIR}/disasm.cpp"
  "${DETOURS_SRC_DIR}/image.cpp"
  "${DETOURS_SRC_DIR}/creatwth.cpp"
  "${DETOURS_SRC_DIR}/disolx64.cpp"
)
target_include_directories(detours_static PUBLIC "${DETOURS_SRC_DIR}")
target_compile_definitions(detours_static PRIVATE WIN32_LEAN_AND_MEAN _AMD64_ DETOURS_X64 DETOURS_64BIT)
target_compile_options(detours_static PRIVATE /W3 /wd4100 /wd4244 /wd4267 /wd4996)

# ---------------------------------------------------------------------------
# 2. Companion call-forwarding shim (fw_nvngx.dll, MUST contain "nvngx.dll" and /Ob0)
# ---------------------------------------------------------------------------
add_library(fw_shim SHARED src/fw_shim.cpp)
set_target_properties(fw_shim PROPERTIES
  OUTPUT_NAME "fw_nvngx"
  PREFIX ""
  SUFFIX ".dll"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/isolated_import_libs"
)
target_compile_options(fw_shim PRIVATE /Ob0 /GS- /utf-8)
target_compile_definitions(fw_shim PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_link_libraries(fw_shim PRIVATE kernel32)

# Generate RC script embedding fw_nvngx.dll as RCDATA resource FW_LATEWARP_SHIM
# Use bare filename + target_include_directories($<TARGET_FILE_DIR:fw_shim>) to avoid rc.exe non-ASCII path issues.
set(FW_SHIM_RC "${CMAKE_CURRENT_BINARY_DIR}/fw_shim_embed.rc")
file(WRITE "${FW_SHIM_RC}" "FW_LATEWARP_SHIM RCDATA \"fw_nvngx.dll\"\n")

# ---------------------------------------------------------------------------
# 2b. Offline HLSL shader compilation (fxc.exe -> static DXBC headers)
#     Eliminates ~2.5-2.9s first-frame runtime D3DCompile freeze.
# ---------------------------------------------------------------------------
file(GLOB FW_FXC_HINTS LIST_DIRECTORIES true "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64")
list(SORT FW_FXC_HINTS ORDER DESCENDING)
find_program(FW_FXC_EXE fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" ${FW_FXC_HINTS} REQUIRED)
message(STATUS "Found fxc.exe for offline shader compilation: ${FW_FXC_EXE}")

set(FW_SHADER_OUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
file(MAKE_DIRECTORY "${FW_SHADER_OUT_DIR}")

set(FW_SHADER_NAMES
  hud_mask
  hud_compose
  edges
  weapon_layer
  depth24
  hold
  debug
  background
)
set(FW_GENERATED_SHADER_HEADERS "")
foreach(SH_NAME IN LISTS FW_SHADER_NAMES)
  set(SH_SRC_REL "src/shaders/${SH_NAME}.hlsl")
  set(SH_SRC_ABS "${CMAKE_CURRENT_SOURCE_DIR}/${SH_SRC_REL}")
  set(SH_OUT_ABS "${FW_SHADER_OUT_DIR}/fw_cs_${SH_NAME}.h")
  file(RELATIVE_PATH SH_OUT_REL "${CMAKE_CURRENT_SOURCE_DIR}" "${SH_OUT_ABS}")
  add_custom_command(
    OUTPUT "${SH_OUT_ABS}"
    COMMAND "${FW_FXC_EXE}" /nologo /T cs_5_0 /E main /O3 /Vn "g_fw_cs_${SH_NAME}" /Fh "${SH_OUT_REL}" "${SH_SRC_REL}"
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    DEPENDS "${SH_SRC_ABS}"
    COMMENT "Offline compiling HLSL shader ${SH_NAME}.hlsl (cs_5_0 /O3)"
    VERBATIM
  )
  list(APPEND FW_GENERATED_SHADER_HEADERS "${SH_OUT_ABS}")
endforeach()
add_custom_target(fw_compiled_shaders DEPENDS ${FW_GENERATED_SHADER_HEADERS})

# ---------------------------------------------------------------------------
# 3. Main standalone dxgi.dll proxy (zero ReShade, zero UI menu, pure INI)
# ---------------------------------------------------------------------------
add_library(fw_dxgi_proxy SHARED
  src/dllmain.cpp
  src/fw_log.cpp
  src/fw_config.cpp
  src/dxgi_proxy.cpp
  src/dxgi_hooks.cpp
  src/streamline_ngx_hooks.cpp
  src/frame_warp_core.cpp
  src/dxgi_thunks.asm
  src/dxgi.def
  src/version_info.rc
  "${FW_SHIM_RC}"
)
add_dependencies(fw_dxgi_proxy fw_shim fw_compiled_shaders)

set_target_properties(fw_dxgi_proxy PROPERTIES
  OUTPUT_NAME "dxgi"
  ARCHIVE_OUTPUT_NAME "fw_dxgi_proxy_import"
  ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/isolated_import_libs"
  PREFIX ""
  SUFFIX ".dll"
)

target_include_directories(fw_dxgi_proxy PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/Streamline/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DLSS/include"
  "${FW_SHADER_OUT_DIR}"
  "$<TARGET_FILE_DIR:fw_shim>"
)

target_compile_definitions(fw_dxgi_proxy PRIVATE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  UNICODE
  _UNICODE
  _CRT_SECURE_NO_WARNINGS
)

target_compile_options(fw_dxgi_proxy PRIVATE
  $<$<COMPILE_LANGUAGE:CXX>:/utf-8 /bigobj /EHsc /W3 /wd4100 /wd4244 /wd4267 /wd4996>
)

# IMPORTANT: Never statically link dxgi.lib or d3d12.lib or d3dcompiler.lib!
target_link_libraries(fw_dxgi_proxy PRIVATE
  detours_static
  kernel32
  user32
  advapi32
  version
  dxguid
)

# ---------------------------------------------------------------------------
# 4. Pure CPU unit tests (no GPU / no game required)
# ---------------------------------------------------------------------------
enable_testing()
add_executable(fw_unit_tests
  tests/fw_unit_tests.cpp
  src/fw_log.cpp
  src/fw_config.cpp
)
target_include_directories(fw_unit_tests PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(fw_unit_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(fw_unit_tests PRIVATE /utf-8 /EHsc /W3)
target_link_libraries(fw_unit_tests PRIVATE kernel32)
add_test(NAME fw_unit_tests COMMAND fw_unit_tests)
