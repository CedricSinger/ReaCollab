cmake_minimum_required(VERSION 3.21)

project(reacollab VERSION 0.1.0 LANGUAGES C CXX)
if(APPLE)
  enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Link the MSVC runtime statically so users do not need the VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(REACOLLAB_BUILD_TESTS "Build unit tests" ON)

set(VENDOR_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor)
set(REAPER_SDK_DIR ${VENDOR_DIR}/reaper-sdk/sdk)
set(WDL_DIR ${VENDOR_DIR}/WDL/WDL)

if(NOT EXISTS ${REAPER_SDK_DIR}/reaper_plugin.h OR NOT EXISTS ${WDL_DIR}/swell/swell.h)
  message(FATAL_ERROR
    "Vendored dependencies are missing. Run: git submodule update --init")
endif()

configure_file(src/build_info.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/build_info.h @ONLY)

# ---------------------------------------------------------------------------
# Core library: logic without any REAPER API dependency (unit-testable).
# ---------------------------------------------------------------------------
add_library(reacollab_core STATIC
  src/core/version.cpp
)
target_include_directories(reacollab_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_BINARY_DIR}/generated
)

# ---------------------------------------------------------------------------
# REAPER extension
# ---------------------------------------------------------------------------
add_library(reaper_reacollab SHARED
  src/main.cpp
  src/reaper_api.cpp
)
target_link_libraries(reaper_reacollab PRIVATE reacollab_core)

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
  target_compile_definitions(reaper_reacollab PRIVATE SWELL_PROVIDED_BY_APP)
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
  target_compile_options(reaper_reacollab PRIVATE /W3 /permissive- /utf-8)
else()
  target_compile_options(reacollab_core PRIVATE -Wall -Wextra)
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
