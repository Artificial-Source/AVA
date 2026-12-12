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

set(CURSES_NEED_NCURSES TRUE)
set(CURSES_NEED_WIDE TRUE)
find_package(Curses REQUIRED)

# Run `tui01 -l` to list the window resize scenarios; see the top of tui01-window-resize.cpp.
add_executable(tui01 tui01-window-resize.cpp screen_cells.cpp)
target_include_directories(tui01 PRIVATE ${CURSES_INCLUDE_DIRS})
target_link_libraries(tui01 PRIVATE AVA::tui AVA::terminal ${CURSES_LIBRARIES})
