cmake_minimum_required(VERSION 3.16)
project(openhttp_consumer LANGUAGES C CXX)

find_package(openhttp 1.0 CONFIG REQUIRED)

add_executable(openhttp_c_consumer main.c)
target_compile_features(openhttp_c_consumer PRIVATE c_std_11)
target_link_libraries(openhttp_c_consumer PRIVATE openhttp::openhttp)

add_executable(openhttp_cpp_consumer main.cpp)
target_compile_features(openhttp_cpp_consumer PRIVATE cxx_std_11)
target_link_libraries(openhttp_cpp_consumer PRIVATE openhttp::openhttp)
