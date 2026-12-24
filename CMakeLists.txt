cmake_minimum_required(VERSION 3.15)
project(libconveyor CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

include(CMakePackageConfigHelpers)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

option(ENABLE_COVERAGE "Enable coverage reporting" OFF)
if(ENABLE_COVERAGE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        add_compile_options(--coverage -O0 -g)
        add_link_options(--coverage)
    endif()
endif()

# Pure-Telos libconveyor build: all library runtime code lives in telos/modules/*.telos
set(_conveyor_enable_telos TRUE)
if(DEFINED ENV{TELOS_ROOT} AND NOT "$ENV{TELOS_ROOT}" STREQUAL "")
    set(_default_telos_root "$ENV{TELOS_ROOT}")
else()
    set(_default_telos_root "${CMAKE_CURRENT_SOURCE_DIR}/../project_telos")
endif()
set(TELOS_ROOT "${_default_telos_root}" CACHE PATH
    "Path to project_telos repository containing cmake/TelosMacros.cmake")
set(_conveyor_telos_macros "${TELOS_ROOT}/cmake/TelosMacros.cmake")
if(NOT EXISTS "${_conveyor_telos_macros}")
    message(FATAL_ERROR
        "Pure-Telos libconveyor requires TelosMacros.cmake at '${_conveyor_telos_macros}'. "
        "Set -DTELOS_ROOT=<path_to_project_telos>.")
endif()

include("${_conveyor_telos_macros}")
telos_add_library(conveyor_telos
    WORKSPACE "${CMAKE_CURRENT_SOURCE_DIR}/telos"
    OPT O3
    LTO
)

# Public `conveyor` library target backed 100% by the verified Telos static archive
add_library(conveyor INTERFACE)
target_link_libraries(conveyor INTERFACE
    $<BUILD_INTERFACE:conveyor_telos>
    Threads::Threads
)
target_compile_definitions(conveyor INTERFACE $<BUILD_INTERFACE:LIBCONVEYOR_USE_TELOS=1>)
target_include_directories(conveyor INTERFACE
    $<INSTALL_INTERFACE:include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

# --- Exports ---
export(TARGETS conveyor
    FILE conveyor-targets.cmake
    NAMESPACE libconveyor::
)

# --- Installation ---
install(TARGETS conveyor
    EXPORT conveyor-targets
    INCLUDES DESTINATION include
)

install(DIRECTORY include/libconveyor/
    DESTINATION include/libconveyor
    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
)

install(EXPORT conveyor-targets
    FILE conveyor-targets.cmake
    NAMESPACE libconveyor::
    DESTINATION lib/cmake/libconveyor
)

configure_package_config_file(conveyorConfig.cmake.in libconveyorConfig.cmake
    INSTALL_DESTINATION lib/cmake/libconveyor
)

# Enable testing
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(external/googletest)
    add_subdirectory(test)
    add_subdirectory(benchmark)
endif()
