cmake_minimum_required(VERSION 3.15)
project(libconveyor CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(CMakePackageConfigHelpers)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(
  concurrentqueue
  GIT_REPOSITORY https://github.com/cameron314/concurrentqueue.git
  GIT_TAG        master
)
FetchContent_MakeAvailable(concurrentqueue)

option(ENABLE_COVERAGE "Enable coverage reporting" OFF)
if(ENABLE_COVERAGE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        add_compile_options(--coverage -O0 -g)
        add_link_options(--coverage)
    endif()
endif()

set(LIBCONVEYOR_USE_TELOS "AUTO" CACHE STRING "Link verified Telos core library (AUTO|ON|OFF)")
set_property(CACHE LIBCONVEYOR_USE_TELOS PROPERTY STRINGS AUTO ON OFF)

string(TOUPPER "${LIBCONVEYOR_USE_TELOS}" _conveyor_telos_mode)
set(_conveyor_enable_telos FALSE)
if(_conveyor_telos_mode STREQUAL "OFF" OR _conveyor_telos_mode STREQUAL "FALSE" OR _conveyor_telos_mode STREQUAL "0" OR _conveyor_telos_mode STREQUAL "NO")
    set(_conveyor_enable_telos FALSE)
elseif(_conveyor_telos_mode STREQUAL "ON" OR _conveyor_telos_mode STREQUAL "TRUE" OR _conveyor_telos_mode STREQUAL "1" OR _conveyor_telos_mode STREQUAL "YES" OR _conveyor_telos_mode STREQUAL "AUTO")
    if(DEFINED ENV{TELOS_ROOT} AND NOT "$ENV{TELOS_ROOT}" STREQUAL "")
        set(_default_telos_root "$ENV{TELOS_ROOT}")
    else()
        set(_default_telos_root "${CMAKE_CURRENT_SOURCE_DIR}/../project_telos")
    endif()
    set(TELOS_ROOT "${_default_telos_root}" CACHE PATH
        "Path to project_telos repository containing cmake/TelosMacros.cmake")
    set(_conveyor_telos_macros "${TELOS_ROOT}/cmake/TelosMacros.cmake")
    set(_conveyor_telos_bin_found FALSE)
    if(DEFINED TELOS_BIN AND EXISTS "${TELOS_BIN}" AND NOT IS_DIRECTORY "${TELOS_BIN}")
        set(_conveyor_telos_bin_found TRUE)
    elseif(EXISTS "${TELOS_ROOT}/build/telos" AND NOT IS_DIRECTORY "${TELOS_ROOT}/build/telos")
        set(_conveyor_telos_bin_found TRUE)
    else()
        find_program(_conveyor_telos_in_path NAMES telos)
        if(_conveyor_telos_in_path)
            set(_conveyor_telos_bin_found TRUE)
        endif()
        unset(_conveyor_telos_in_path CACHE)
    endif()
    if(_conveyor_telos_mode STREQUAL "AUTO")
        if(EXISTS "${_conveyor_telos_macros}" AND _conveyor_telos_bin_found)
            set(_conveyor_enable_telos TRUE)
            message(STATUS "libconveyor: LIBCONVEYOR_USE_TELOS=AUTO enabled verified Telos core (${TELOS_ROOT})")
        else()
            set(_conveyor_enable_telos FALSE)
            message(STATUS "libconveyor: LIBCONVEYOR_USE_TELOS=AUTO could not find TelosMacros.cmake + telos binary; using C++ fallback")
        endif()
    else()
        if(NOT EXISTS "${_conveyor_telos_macros}")
            message(FATAL_ERROR
                "LIBCONVEYOR_USE_TELOS=ON requires TelosMacros.cmake, but '${_conveyor_telos_macros}' was not found. "
                "Set -DTELOS_ROOT=<path_to_project_telos> or disable with -DLIBCONVEYOR_USE_TELOS=OFF.")
        endif()
        set(_conveyor_enable_telos TRUE)
    endif()
else()
    message(FATAL_ERROR "Invalid LIBCONVEYOR_USE_TELOS='${LIBCONVEYOR_USE_TELOS}'; expected AUTO, ON, or OFF.")
endif()

# Define the library
add_library(conveyor STATIC
    src/conveyor.cpp
    src/ThreadPool.cpp
)
set_target_properties(conveyor PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(_conveyor_enable_telos)
    include("${_conveyor_telos_macros}")
    telos_add_library(conveyor_telos
        WORKSPACE "${CMAKE_CURRENT_SOURCE_DIR}/telos"
        OPT O3
        LTO
    )
    target_link_libraries(conveyor PUBLIC $<BUILD_INTERFACE:conveyor_telos>)
    target_compile_definitions(conveyor PUBLIC $<BUILD_INTERFACE:LIBCONVEYOR_USE_TELOS=1>)
endif()

# Specify include directories
target_include_directories(conveyor PUBLIC
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${concurrentqueue_SOURCE_DIR}>
)

# --- Exports ---
# This creates the `conveyor-targets.cmake` file in the build directory
export(TARGETS conveyor
    FILE conveyor-targets.cmake
    NAMESPACE libconveyor::
)

# --- Installation ---
install(TARGETS conveyor
    EXPORT conveyor-targets
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    RUNTIME DESTINATION bin
    INCLUDES DESTINATION include
)

install(DIRECTORY include/libconveyor/
    DESTINATION include/libconveyor
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)

# Export package for find_package()
install(EXPORT conveyor-targets
    FILE conveyor-targets.cmake
    NAMESPACE libconveyor::
    DESTINATION lib/cmake/libconveyor
)

include(CMakePackageConfigHelpers)

# ... (rest of the file until the config part)

# Generate a config file for find_package()
configure_package_config_file(conveyorConfig.cmake.in libconveyorConfig.cmake
    INSTALL_DESTINATION lib/cmake/libconveyor
)





# Add the test subdirectory

# Enable testing
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(external/googletest)
    add_subdirectory(test)
    add_subdirectory(benchmark)
endif()