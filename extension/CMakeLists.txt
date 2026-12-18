cmake_minimum_required(VERSION 3.21)

project(reacollab VERSION 0.1.0 LANGUAGES C CXX)
if(APPLE)
  enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)  # e.g. zlib: keep it out of the extension's exports
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Link the MSVC runtime statically so users do not need the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(REACOLLAB_BUILD_TESTS "Build unit tests" ON)

set(VENDOR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor)
set(REAPER_SDK_DIR ${VENDOR_DIR}/reaper-sdk/sdk)
set(WDL_DIR ${VENDOR_DIR}/WDL/WDL)
set(GENERATED_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)

foreach(dep reaper-sdk/sdk/reaper_plugin.h WDL/WDL/swell/swell.h
            IXWebSocket/CMakeLists.txt json/single_include/nlohmann/json.hpp)
  if(NOT EXISTS ${VENDOR_DIR}/${dep})
    message(FATAL_ERROR "Vendored dependency ${dep} is missing. Run: git submodule update --init")
  endif()
endforeach()

configure_file(src/build_info.h.in ${GENERATED_DIR}/build_info.h @ONLY)

# ---------------------------------------------------------------------------
# ReaImGui C++ API header (UI). ReaImGui itself is installed by the user via
# ReaPack; we only need its generated header, pinned to a release and hash.
# Offline builds: pass -DREACOLLAB_REAIMGUI_HEADER=/path/to/reaper_imgui_functions.h
# ---------------------------------------------------------------------------
set(REAIMGUI_VERSION 0.10.0.5)
set(REAIMGUI_HEADER_SHA256 fa4a8fd0a3fe9ee52206f3eaec2418b7f6c46960ad0ac6af309c6e03a6de8d38)
set(REACOLLAB_REAIMGUI_HEADER "" CACHE FILEPATH "Local copy of reaper_imgui_functions.h")
set(REAIMGUI_INCLUDE_DIR ${GENERATED_DIR}/reaimgui)
set(REAIMGUI_HEADER ${REAIMGUI_INCLUDE_DIR}/reaper_imgui_functions.h)
if(REACOLLAB_REAIMGUI_HEADER)
  configure_file(${REACOLLAB_REAIMGUI_HEADER} ${REAIMGUI_HEADER} COPYONLY)
else()
  file(DOWNLOAD
    https://github.com/cfillion/reaimgui/releases/download/v${REAIMGUI_VERSION}/reaper_imgui_functions.h
    ${REAIMGUI_HEADER}
    EXPECTED_HASH SHA256=${REAIMGUI_HEADER_SHA256}
    TLS_VERIFY ON
    STATUS reaimgui_status)
  list(GET reaimgui_status 0 reaimgui_code)
  if(NOT reaimgui_code EQUAL 0)
    message(FATAL_ERROR "Downloading the ReaImGui header failed: ${reaimgui_status}")
  endif()
endif()

# ---------------------------------------------------------------------------
# Third-party libraries
# ---------------------------------------------------------------------------
# IXWebSocket: plain ws:// for now (Tailscale encrypts); TLS for wss:// comes later.
set(USE_TLS OFF CACHE BOOL "" FORCE)
set(USE_ZLIB OFF CACHE BOOL "" FORCE)
set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(${VENDOR_DIR}/IXWebSocket ${CMAKE_CURRENT_BINARY_DIR}/ixwebsocket EXCLUDE_FROM_ALL)

# zlib from WDL (deflate/inflate for plugin packages).
set(WDL_ZLIB_DIR ${WDL_DIR}/zlib)
add_library(wdl_zlib STATIC
  ${WDL_ZLIB_DIR}/adler32.c ${WDL_ZLIB_DIR}/crc32.c ${WDL_ZLIB_DIR}/deflate.c
  ${WDL_ZLIB_DIR}/inffast.c ${WDL_ZLIB_DIR}/inflate.c ${WDL_ZLIB_DIR}/inftrees.c
  ${WDL_ZLIB_DIR}/trees.c ${WDL_ZLIB_DIR}/zutil.c)
target_include_directories(wdl_zlib SYSTEM PUBLIC ${WDL_ZLIB_DIR})
if(MSVC)
  target_compile_definitions(wdl_zlib PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(wdl_zlib PRIVATE /W0)
else()
  target_compile_options(wdl_zlib PRIVATE -w)
endif()

add_library(nlohmann_json INTERFACE)
target_include_directories(nlohmann_json SYSTEM INTERFACE ${VENDOR_DIR}/json/single_include)

# ---------------------------------------------------------------------------
# Core library: logic without any REAPER API dependency (unit-testable).
# ---------------------------------------------------------------------------
add_library(reacollab_core STATIC
  src/core/version.cpp
  src/core/protocol.cpp
  src/core/session_client.cpp
  src/core/url.cpp
  src/core/sha256.cpp
  src/core/chunk.cpp
  src/core/media.cpp
  src/core/project_state.cpp
  src/core/history.cpp
  src/core/sync_engine.cpp
  src/core/base64.cpp
  src/core/plugins.cpp
  src/core/fxfiles.cpp
  src/core/plugin_sync.cpp
  src/core/render.cpp
  src/core/render_sync.cpp
)
target_include_directories(reacollab_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${GENERATED_DIR}
)
target_link_libraries(reacollab_core PUBLIC nlohmann_json)

# ---------------------------------------------------------------------------
# Network library: WebSocket transport (runs its own thread, no REAPER API).
# ---------------------------------------------------------------------------
add_library(reacollab_net STATIC
  src/net/ws_transport.cpp
  src/net/blob_client.cpp
  src/net/media_library.cpp
  src/net/zip.cpp
  src/net/plugin_files.cpp
)
target_link_libraries(reacollab_net PUBLIC reacollab_core PRIVATE ixwebsocket wdl_zlib)
if(WIN32)
  # IXWebSocket pulls in windows.h; its min/max macros would break std::min/std::max.
  target_compile_definitions(reacollab_net PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# ---------------------------------------------------------------------------
# REAPER extension
# ---------------------------------------------------------------------------
add_library(reaper_reacollab SHARED
  src/main.cpp
  src/reaper_api.cpp
  src/plugin/app.cpp
  src/plugin/control_surface.cpp
  src/plugin/fx_access.cpp
  src/plugin/plugin_host.cpp
  src/plugin/project.cpp
  src/plugin/proxy_tracks.cpp
  src/plugin/reaper_project.cpp
  src/plugin/render_host.cpp
  src/plugin/script_api.cpp
  src/ui/imgui_api.cpp
  src/ui/plugins_window.cpp
  src/ui/session_window.cpp
)
target_link_libraries(reaper_reacollab PRIVATE reacollab_net)
target_include_directories(reaper_reacollab PRIVATE ${REAIMGUI_INCLUDE_DIR})

# reaper_plugin.h includes "../WDL/swell/swell.h" on non-Windows platforms;
# adding WDL_DIR makes that relative include resolve to vendor/WDL/WDL/swell.
target_include_directories(reaper_reacollab PRIVATE
  ${REAPER_SDK_DIR}
  ${WDL_DIR}
)

set_target_properties(reaper_reacollab PROPERTIES
  PREFIX ""                       # REAPER only loads files named reaper_*.{dll,dylib,so}
  OUTPUT_NAME reaper_reacollab
)

if(WIN32)
  target_compile_definitions(reaper_reacollab PRIVATE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
else()
  # On macOS/Linux SWELL (Win32 emulation) is provided by REAPER itself.
  # NOMINMAX keeps swell-types.h from defining min/max macros (they break std::min/std::max).
  target_compile_definitions(reaper_reacollab PRIVATE SWELL_PROVIDED_BY_APP NOMINMAX)
  if(APPLE)
    target_sources(reaper_reacollab PRIVATE ${WDL_DIR}/swell/swell-modstub.mm)
    set_target_properties(reaper_reacollab PROPERTIES SUFFIX ".dylib")
    target_link_libraries(reaper_reacollab PRIVATE "-framework AppKit")
  else()
    target_sources(reaper_reacollab PRIVATE ${WDL_DIR}/swell/swell-modstub-generic.cpp)
    target_link_libraries(reaper_reacollab PRIVATE ${CMAKE_DL_LIBS})
    target_link_options(reaper_reacollab PRIVATE "-Wl,--no-undefined")
  endif()
endif()

if(MSVC)
  target_compile_options(reacollab_core PRIVATE /W4 /permissive- /utf-8)
  target_compile_options(reacollab_net PRIVATE /W4 /permissive- /utf-8)
  target_compile_options(reaper_reacollab PRIVATE /W3 /permissive- /utf-8 /bigobj)
else()
  target_compile_options(reacollab_core PRIVATE -Wall -Wextra)
  target_compile_options(reacollab_net PRIVATE -Wall -Wextra)
endif()

install(TARGETS reaper_reacollab
  RUNTIME DESTINATION UserPlugins
  LIBRARY DESTINATION UserPlugins)

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(REACOLLAB_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
