cmake_minimum_required(VERSION 3.20)
project(discord_ext_voice LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(CheckIPOSupported)
check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_ERROR)
if(NOT IPO_SUPPORTED)
    message(STATUS "IPO/LTO not supported: ${IPO_ERROR}")
endif()

if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

find_package(Python COMPONENTS Interpreter Development.Module REQUIRED)
find_package(pybind11 CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(Boost REQUIRED COMPONENTS json)
find_package(OpenSSL REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(AVFORMAT REQUIRED IMPORTED_TARGET libavformat)
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec)
pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil)
pkg_check_modules(SWRESAMPLE REQUIRED IMPORTED_TARGET libswresample)
pkg_check_modules(SODIUM REQUIRED IMPORTED_TARGET libsodium)
pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)

# libdave (prebuilt in third_party/libdave or system-installed)
set(LIBDAVE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdave" CACHE PATH "Path to libdave root")
find_path(LIBDAVE_INCLUDE_DIR
    NAMES dave/dave.h
    PATHS "${LIBDAVE_ROOT}/include" /usr/include /usr/local/include
    REQUIRED
)
find_library(LIBDAVE_LIBRARY
    NAMES dave
    PATHS "${LIBDAVE_ROOT}/lib" /usr/lib /usr/local/lib
    REQUIRED
)

add_library(dave SHARED IMPORTED)
set_target_properties(dave PROPERTIES
    IMPORTED_LOCATION "${LIBDAVE_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${LIBDAVE_INCLUDE_DIR}"
)

set(CPP_SOURCES
    cpp/src/rtp_crypto.cpp
    cpp/src/dave_manager.cpp
    cpp/src/audio_decoder.cpp
    cpp/src/audio_recorder.cpp
    cpp/src/voice_engine.cpp
    cpp/src/voice_websocket.cpp
    cpp/src/voice_gateway.cpp
    cpp/src/bindings.cpp
)

pybind11_add_module(_native MODULE ${CPP_SOURCES})

target_include_directories(_native PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/cpp/include"
    "${LIBDAVE_INCLUDE_DIR}"
)

target_link_libraries(_native PRIVATE
    Boost::headers
    Boost::json
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    PkgConfig::AVFORMAT
    PkgConfig::AVCODEC
    PkgConfig::AVUTIL
    PkgConfig::SWRESAMPLE
    PkgConfig::SODIUM
    PkgConfig::OPUS
    dave
)

target_compile_options(_native PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    $<$<CONFIG:Release>:-O3>
    $<$<CONFIG:Release>:-DNDEBUG>
    $<$<CONFIG:Release>:-ffunction-sections>
    $<$<CONFIG:Release>:-fdata-sections>
    $<$<CONFIG:Release>:-fvisibility=hidden>
    $<$<CONFIG:Release>:-fvisibility-inlines-hidden>
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(_native PRIVATE
        $<$<CONFIG:Release>:-Wl,--gc-sections>
        $<$<CONFIG:Release>:-Wl,-s>
    )
endif()

if(IPO_SUPPORTED)
    set_property(TARGET _native PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()

# Ensure _native.so can locate libdave.so bundled alongside it
set_target_properties(_native PROPERTIES
    BUILD_RPATH "$ORIGIN;${LIBDAVE_ROOT}/lib"
    INSTALL_RPATH "$ORIGIN"
)

install(TARGETS _native LIBRARY DESTINATION discord_ext_voice)
install(FILES "${LIBDAVE_LIBRARY}" DESTINATION discord_ext_voice)
