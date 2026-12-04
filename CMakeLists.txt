cmake_minimum_required(VERSION 3.21)

project(omnikv-transfer VERSION 0.1.0 LANGUAGES CXX)

add_executable(omnikv-transfer src/main.cpp)
target_compile_features(omnikv-transfer PRIVATE cxx_std_20)
set_target_properties(omnikv-transfer PROPERTIES CXX_EXTENSIONS OFF)

if(MSVC)
    target_compile_options(omnikv-transfer PRIVATE /W4 /permissive-)
else()
    target_compile_options(omnikv-transfer PRIVATE -Wall -Wextra -Wpedantic)
endif()

install(TARGETS omnikv-transfer RUNTIME DESTINATION bin)
