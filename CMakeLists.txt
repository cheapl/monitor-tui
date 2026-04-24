cmake_minimum_required(VERSION 3.14)
project(monitor-tui LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ── fetch FTXUI ──────────────────────────────────────────────────
include(FetchContent)
FetchContent_Declare(ftxui
    GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI
    GIT_TAG        v5.0.0
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(ftxui)

# ── target ───────────────────────────────────────────────────────
add_executable(monitor-tui
    src/main.cpp
    src/monitor.cpp
)

target_link_libraries(monitor-tui PRIVATE
    ftxui::component
    ftxui::dom
    ftxui::screen
)

if(WIN32)
    target_link_libraries(monitor-tui PRIVATE iphlpapi)
endif()

target_compile_options(monitor-tui PRIVATE -Wall -Wextra -O2)
