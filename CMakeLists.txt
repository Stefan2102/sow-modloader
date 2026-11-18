cmake_minimum_required(VERSION 3.24)

project(sow_modloader
    VERSION 0.1.0
    DESCRIPTION "Native plugin loader for Middle-earth: Shadow of War"
    LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The game is 64-bit only; configure with an x64 toolchain.")
endif()

if(NOT MSVC)
    message(FATAL_ERROR "Only the MSVC toolchain is supported.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Link the CRT statically so the loader and plugins do not depend on the
# redistributable that happens to be installed on the player's machine.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

option(SML_BUILD_TESTS "Build unit tests" ON)
option(SML_BUILD_EXAMPLES "Build example plugins" ON)

add_library(sml_warnings INTERFACE)
target_compile_options(sml_warnings INTERFACE
    $<$<COMPILE_LANGUAGE:C,CXX>:/W4 /permissive- /utf-8>)
target_compile_definitions(sml_warnings INTERFACE
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

add_subdirectory(thirdparty)
add_subdirectory(loader)

if(SML_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(SML_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
