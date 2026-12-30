cmake_minimum_required(VERSION 3.15...4.10)
project(alacout VERSION 1.0.0 LANGUAGES CXX)

if(MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
                 Debug Release RelWithDebInfo MinSizeRel)
endif()

find_package(Threads REQUIRED)

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(_alacout_top_level ON)
else()
    set(_alacout_top_level OFF)
endif()

option(ALACOUT_BUILD_CLI "Build the alacout CLI executable" ${_alacout_top_level})
option(ALACOUT_BUILD_TESTS "Build the alacout unit tests" ${_alacout_top_level})
option(ALACOUT_BUILD_FUZZER "Build the libFuzzer target" OFF)

add_library(alacout_lib STATIC
    src/messages.cpp
    src/temp_file.cpp
    src/alac_codec.cpp
    src/alac_search.cpp
    src/packet.cpp
    src/isobmff.cpp
    src/caf.cpp
    src/alacout.cpp
)

target_include_directories(alacout_lib
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(alacout_lib PRIVATE Threads::Threads)

if(MSVC)
    target_compile_options(alacout_lib PRIVATE /W4 /permissive-)
else()
    target_compile_options(alacout_lib PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
endif()

if(ALACOUT_BUILD_CLI)
    add_executable(alacout src/main.cpp)
    target_link_libraries(alacout PRIVATE alacout_lib)
    target_compile_definitions(alacout PRIVATE ALACOUT_VERSION="${PROJECT_VERSION}")
    if(MSVC)
        target_compile_options(alacout PRIVATE /W4 /permissive-)
    else()
        target_compile_options(alacout PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
    endif()
    install(TARGETS alacout DESTINATION bin)
endif()

if(ALACOUT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(ALACOUT_BUILD_FUZZER)
    # the library needs coverage instrumentation too, or the fuzzer runs blind
    target_compile_options(alacout_lib PRIVATE -fsanitize=fuzzer-no-link,address,undefined -fno-omit-frame-pointer)
    add_executable(fuzz_process tests/fuzz_process.cpp)
    target_link_libraries(fuzz_process PRIVATE alacout_lib)
    target_compile_options(fuzz_process PRIVATE -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)
    target_link_options(fuzz_process PRIVATE -fsanitize=fuzzer,address,undefined)
endif()

# optional comparison tool; point it at a checkout of github.com/macosforge/alac, nothing is copied here
set(ALACOUT_APPLE_ALAC_DIR "" CACHE PATH "Checkout of Apple's ALAC sources, for tests/apple_reference.cpp")
if(ALACOUT_APPLE_ALAC_DIR)
    enable_language(C)
    set(_apple "${ALACOUT_APPLE_ALAC_DIR}/codec")
    add_library(apple_alac STATIC EXCLUDE_FROM_ALL
        ${_apple}/ALACBitUtilities.c ${_apple}/ALACDecoder.cpp ${_apple}/EndianPortable.c
        ${_apple}/ag_dec.c ${_apple}/dp_dec.c ${_apple}/matrix_dec.c)
    target_include_directories(apple_alac SYSTEM PUBLIC ${_apple})
    # the sources only know x86
    target_compile_definitions(apple_alac PRIVATE TARGET_RT_LITTLE_ENDIAN=1)
    target_compile_options(apple_alac PRIVATE -w)
    add_executable(apple_reference tests/apple_reference.cpp)
    target_include_directories(apple_reference PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(apple_reference PRIVATE alacout_lib apple_alac Threads::Threads)
    target_compile_options(apple_reference PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow)
endif()
