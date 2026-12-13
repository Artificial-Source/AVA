cmake_minimum_required(VERSION 3.10...4.4.2)

project(ava-tui-tests
        VERSION 0.0
        DESCRIPTION "Tests related to the TUI."
        LANGUAGES CXX C
)

option(AVA_ENABLE_EXPERIMENTAL_TIMER_TEST "Register the experimental TUI timer stress test" OFF)
if (AVA_ENABLE_EXPERIMENTAL_TIMER_TEST AND NOT (OptionEnableAvaBuildTests AND OptionEnableLibcwd))
  message(FATAL_ERROR "AVA_ENABLE_EXPERIMENTAL_TIMER_TEST requires AVA tests and libcwd to be enabled")
endif ()

if (OptionEnableLibcwd)
  add_executable(tui00 TuiTimer-stress-test.cpp)
  # Like the window-resize test, rescan the complete debug printer dependency cycle.
  set(tui00_debug_libraries ${AVA_FRONTEND_LIBRARIES} ${AVA_BACKEND_LIBRARIES} AVA::app_common)
  list(REMOVE_DUPLICATES tui00_debug_libraries)
  list(JOIN tui00_debug_libraries "," tui00_debug_link_group)
  target_link_libraries(tui00 PRIVATE ${AICXX_OBJECTS_LIST} "$<LINK_GROUP:RESCAN,${tui00_debug_link_group}>")

  if (AVA_ENABLE_EXPERIMENTAL_TIMER_TEST)
    # This directory is configured before top-level testing is enabled. Run CTest here.
    enable_testing()
    add_test(NAME ava_experimental.tui_timer COMMAND tui00)
    set_tests_properties(ava_experimental.tui_timer PROPERTIES TIMEOUT 20 LABELS "experimental;tui;offline")
  endif ()
endif ()
