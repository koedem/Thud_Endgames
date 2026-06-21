cmake_minimum_required(VERSION 3.22)
project(Thud_Endgames)

set(CMAKE_CXX_STANDARD 23)

add_executable(Thud_Endgames main.cpp board.cpp moves.cpp index.cpp sym_index.cpp tablebase.cpp)
