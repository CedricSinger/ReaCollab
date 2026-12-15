# Unit tests for reacollab_core (no REAPER required).
# Kept dependency-free for now; switch to a test framework once tests grow (M3).

add_executable(reacollab_tests
  test_main.cpp
  test_version.cpp
)
target_link_libraries(reacollab_tests PRIVATE reacollab_core)

add_test(NAME reacollab_tests COMMAND reacollab_tests)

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
