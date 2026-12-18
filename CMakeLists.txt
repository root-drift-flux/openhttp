cmake_minimum_required(VERSION 3.16)

project(openhttp VERSION 2.1.0 LANGUAGES C)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(CMAKE_SOURCE_DIR STREQUAL PROJECT_SOURCE_DIR)
    set(OPENHTTP_BUILD_TESTS_DEFAULT ON)
else()
    set(OPENHTTP_BUILD_TESTS_DEFAULT OFF)
endif()

option(OPENHTTP_BUILD_TESTS "Build the openhttp parser test suite" ${OPENHTTP_BUILD_TESTS_DEFAULT})
option(OPENHTTP_BUILD_STRESS "Build the long-running randomized stress test" OFF)
option(OPENHTTP_BUILD_BENCHMARKS "Build the benchmark runner" OFF)
option(OPENHTTP_BUILD_FUZZER "Build the libFuzzer harness (requires Clang)" OFF)
option(OPENHTTP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

function(openhttp_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4)
        if(OPENHTTP_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(OPENHTTP_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# Stack protection for this project's own test binaries. The shipped library
# is built without it, so consumers choose hardening flags for their builds.
# MSVC enables /GS stack checks by default.
function(openhttp_enable_hardening target)
    if(NOT MSVC)
        target_compile_options(${target} PRIVATE -fstack-protector-strong)
    endif()
endfunction()

add_library(openhttp STATIC openhttp.c)
add_library(openhttp::openhttp ALIAS openhttp)
target_compile_features(openhttp PUBLIC c_std_11)
target_include_directories(openhttp
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
)
set_target_properties(openhttp PROPERTIES
    PUBLIC_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/openhttp.h"
)
openhttp_enable_warnings(openhttp)

if(OPENHTTP_BUILD_TESTS)
    enable_testing()

    # The test binary compiles the library directly so it can use the
    # allocation-failure hooks that exist only under OPENHTTP_TESTING.
    add_executable(test_openhttp tests/test_openhttp.c openhttp.c)
    target_compile_features(test_openhttp PRIVATE c_std_11)
    target_compile_definitions(test_openhttp PRIVATE OPENHTTP_TESTING)
    target_include_directories(test_openhttp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    openhttp_enable_warnings(test_openhttp)
    openhttp_enable_hardening(test_openhttp)
    add_test(NAME parser_unit COMMAND test_openhttp)

    if(OPENHTTP_BUILD_STRESS)
        add_executable(test_openhttp_stress tests/stress_openhttp.c)
        target_compile_features(test_openhttp_stress PRIVATE c_std_11)
        target_link_libraries(test_openhttp_stress PRIVATE openhttp::openhttp)
        openhttp_enable_warnings(test_openhttp_stress)
        openhttp_enable_hardening(test_openhttp_stress)
        add_test(NAME parser_stress COMMAND test_openhttp_stress)
    endif()
endif()

if(OPENHTTP_BUILD_BENCHMARKS)
    add_executable(openhttp_bench bench/bench_openhttp.c)
    target_compile_features(openhttp_bench PRIVATE c_std_11)
    target_link_libraries(openhttp_bench PRIVATE openhttp::openhttp)
    openhttp_enable_warnings(openhttp_bench)
    if(OPENHTTP_BUILD_TESTS)
        add_test(NAME openhttp_bench_smoke COMMAND openhttp_bench 1)
    endif()
endif()

if(OPENHTTP_BUILD_FUZZER)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "OPENHTTP_BUILD_FUZZER requires Clang")
    endif()
    add_executable(fuzz_openhttp fuzz/fuzz_openhttp.c openhttp.c)
    target_compile_features(fuzz_openhttp PRIVATE c_std_11)
    target_include_directories(fuzz_openhttp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_options(fuzz_openhttp PRIVATE
        -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer
    )
    target_link_options(fuzz_openhttp PRIVATE
        -fsanitize=fuzzer,address,undefined
    )
    openhttp_enable_warnings(fuzz_openhttp)
endif()

install(TARGETS openhttp
    EXPORT openhttpTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

set(OPENHTTP_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/openhttp")

install(EXPORT openhttpTargets
    FILE openhttpTargets.cmake
    NAMESPACE openhttp::
    DESTINATION ${OPENHTTP_CMAKE_INSTALL_DIR}
)

configure_package_config_file(
    cmake/openhttpConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/openhttpConfig.cmake"
    INSTALL_DESTINATION ${OPENHTTP_CMAKE_INSTALL_DIR}
)

write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/openhttpConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/openhttpConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/openhttpConfigVersion.cmake"
    DESTINATION ${OPENHTTP_CMAKE_INSTALL_DIR}
)
