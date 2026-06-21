cmake_minimum_required(VERSION 3.22)
project(Thud_Endgames)

set(CMAKE_CXX_STANDARD 23)

find_package(Threads REQUIRED)

add_executable(Thud_Endgames main.cpp board.cpp moves.cpp index.cpp sym_index.cpp tablebase.cpp)
target_link_libraries(Thud_Endgames PRIVATE Threads::Threads)
