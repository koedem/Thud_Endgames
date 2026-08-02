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

add_executable(Thud_Endgames main.cpp board.cpp moves.cpp index.cpp sym_index.cpp tablebase.cpp ctable.cpp)

# std::jthread / std::barrier / std::atomic_ref need the pthread runtime on
# toolchains that do not fold it into libc.
find_package(Threads REQUIRED)
target_link_libraries(Thud_Endgames PRIVATE Threads::Threads)

# libzstd backs the v5 compressed table format -- the one dependency beyond
# the standard library. Prefer pkg-config, fall back to a plain search.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
endif()
if(TARGET PkgConfig::ZSTD)
    target_link_libraries(Thud_Endgames PRIVATE PkgConfig::ZSTD)
else()
    find_path(ZSTD_INCLUDE_DIR zstd.h)
    find_library(ZSTD_LIBRARY NAMES zstd)
    if(NOT ZSTD_INCLUDE_DIR OR NOT ZSTD_LIBRARY)
        message(FATAL_ERROR
                "libzstd with headers is required for the v5 compressed table format.\n"
                "  Debian/Ubuntu: sudo apt install libzstd-dev\n"
                "  Fedora/RHEL:   sudo dnf install libzstd-devel")
    endif()
    target_include_directories(Thud_Endgames PRIVATE ${ZSTD_INCLUDE_DIR})
    target_link_libraries(Thud_Endgames PRIVATE ${ZSTD_LIBRARY})
endif()
