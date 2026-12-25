# Top-level CMake entry point for HOST builds (running the native unit tests
# on a development machine or in CI).
#
# The Android build does NOT use this file: Gradle points directly at
# app/src/main/cpp/CMakeLists.txt (see app/build.gradle.kts).
#
#   cmake -S . -B build-host -G Ninja
#   cmake --build build-host
#   ctest --test-dir build-host --output-on-failure
cmake_minimum_required(VERSION 3.22.1)

project(iLayer VERSION 0.9.11 LANGUAGES CXX)

option(ILAYER_BUILD_TESTS "Build native tests" ON)

add_subdirectory(app/src/main/cpp)

if(ILAYER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(app/src/test/cpp)
endif()
