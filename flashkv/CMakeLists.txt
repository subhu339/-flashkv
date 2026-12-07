cmake_minimum_required(VERSION 3.16)
project(flashkv VERSION 1.0.0 LANGUAGES CXX)

# ---- Language standard -------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- Default build type Release with -O2 ------------------------------------
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
    add_compile_options(/W4 /O2)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
    if(CMAKE_BUILD_TYPE STREQUAL "Release")
        add_compile_options(-O2)
    endif()
endif()

# ---- Sanitizer option --------------------------------------------------------
# Usage: cmake -DFLASHKV_SANITIZE=ON ..
# This enables AddressSanitizer + UBSan.  For ThreadSanitizer (TSan) run a
# SEPARATE build: cmake -DCMAKE_CXX_FLAGS="-fsanitize=thread -g" ..
# TSan and ASan cannot be enabled together — they instrument different aspects.
option(FLASHKV_SANITIZE "Enable -fsanitize=address,undefined" OFF)
if(FLASHKV_SANITIZE)
    if(MSVC)
        message(WARNING "FLASHKV_SANITIZE is not supported on MSVC; ignored.")
    else()
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
        add_link_options   (-fsanitize=address,undefined)
    endif()
endif()

# ---- Static library: flashkv -------------------------------------------------
set(LIB_SOURCES
    src/bloom_filter.cpp
    src/memtable.cpp
    src/wal.cpp
    src/sstable.cpp
    src/engine.cpp
)

add_library(flashkv STATIC ${LIB_SOURCES})
target_include_directories(flashkv PUBLIC include)

# Link threads (pthreads on Linux, nothing extra on Windows/macOS).
find_package(Threads REQUIRED)
target_link_libraries(flashkv PUBLIC Threads::Threads)

# ---- Executables -------------------------------------------------------------
add_executable(test_engine tests/test_engine.cpp)
target_link_libraries(test_engine PRIVATE flashkv)

add_executable(benchmark tests/benchmark.cpp)
target_link_libraries(benchmark PRIVATE flashkv)

# ---- CTest -------------------------------------------------------------------
enable_testing()
add_test(NAME FlashKVTests COMMAND test_engine)
