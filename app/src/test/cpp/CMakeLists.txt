find_package(Threads REQUIRED)

add_executable(ilayer_runtime_test runtime_test.cpp)
target_link_libraries(ilayer_runtime_test PRIVATE ilayer_core Threads::Threads)
target_compile_options(ilayer_runtime_test PRIVATE -Wall -Wextra -Wpedantic)

add_test(NAME ilayer_runtime_test COMMAND ilayer_runtime_test)
