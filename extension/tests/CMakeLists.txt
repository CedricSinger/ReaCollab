# Unit tests for reacollab_core (no REAPER required).

add_executable(reacollab_tests
  test_main.cpp
  test_version.cpp
  test_session_client.cpp
  test_chunk.cpp
  test_sync_engine.cpp
  test_history.cpp
  test_plugins.cpp
  test_render.cpp
)
target_link_libraries(reacollab_tests PRIVATE reacollab_core)
target_compile_definitions(reacollab_tests PRIVATE
  REACOLLAB_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
if(MSVC)
  target_compile_options(reacollab_tests PRIVATE /utf-8)
endif()
add_test(NAME reacollab_tests COMMAND reacollab_tests)

# Plugin packages on disk: zip, pack, install (no server, no REAPER).
add_executable(reacollab_files_test test_main.cpp test_plugin_files.cpp)
target_link_libraries(reacollab_files_test PRIVATE reacollab_net)
if(MSVC)
  target_compile_options(reacollab_files_test PRIVATE /utf-8)
endif()
if(WIN32)
  target_compile_definitions(reacollab_files_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME reacollab_files_test COMMAND reacollab_files_test)

# Talks to a real server. Skipped (exit code 77) unless REACOLLAB_TEST_SERVER is
# set, e.g. REACOLLAB_TEST_SERVER=127.0.0.1:8740.
add_executable(reacollab_net_test net_test.cpp)
target_link_libraries(reacollab_net_test PRIVATE reacollab_net ixwebsocket)
if(MSVC)
  target_compile_options(reacollab_net_test PRIVATE /utf-8)
endif()
if(WIN32)
  target_compile_definitions(reacollab_net_test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
add_test(NAME reacollab_net_test COMMAND reacollab_net_test)
set_tests_properties(reacollab_net_test PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

# Loads the built extension through a fake REAPER host.
add_executable(reacollab_host_test host_test.cpp)
target_include_directories(reacollab_host_test PRIVATE ${REAPER_SDK_DIR} ${WDL_DIR})
if(WIN32)
  target_compile_definitions(reacollab_host_test PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
  target_compile_definitions(reacollab_host_test PRIVATE SWELL_PROVIDED_BY_APP)
  target_link_libraries(reacollab_host_test PRIVATE ${CMAKE_DL_LIBS})
endif()
add_dependencies(reacollab_host_test reaper_reacollab)
add_test(NAME reacollab_host_test
         COMMAND reacollab_host_test $<TARGET_FILE:reaper_reacollab>)
