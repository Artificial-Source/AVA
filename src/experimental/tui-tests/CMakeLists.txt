cmake_minimum_required(VERSION 3.10...4.4.2)

project(ava-tui-tests
        VERSION 0.0
        DESCRIPTION "Tests related to the TUI."
        LANGUAGES CXX C
)

if (OptionEnableLibcwd)
add_executable(tui00 TuiTimer-stress-test.cpp)
target_link_libraries(tui00 PRIVATE AVA::tui ${AICXX_OBJECTS_LIST})
endif ()
