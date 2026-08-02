cmake_minimum_required(VERSION 3.22)
project(Thud_Endgames)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The solver is only usable optimized (an unoptimized k=5 solve is hours, not
# minutes), so a bare `cmake -B build` defaults to Release rather than to no
# optimization at all.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

add_executable(Thud_Endgames main.cpp board.cpp moves.cpp index.cpp sym_index.cpp tablebase.cpp)

# std::jthread / std::barrier / std::atomic_ref need the pthread runtime on
# toolchains that do not fold it into libc.
find_package(Threads REQUIRED)
target_link_libraries(Thud_Endgames PRIVATE Threads::Threads)
