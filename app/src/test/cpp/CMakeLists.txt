find_package(Threads REQUIRED)

add_executable(ilayer_runtime_test runtime_test.cpp)
target_link_libraries(ilayer_runtime_test PRIVATE ilayer_core Threads::Threads)
target_compile_options(ilayer_runtime_test PRIVATE -Wall -Wextra -Wpedantic)

add_test(NAME ilayer_runtime_test COMMAND ilayer_runtime_test)

add_executable(ilayer_analysis_test analysis_test.cpp)
target_link_libraries(ilayer_analysis_test PRIVATE ilayer_analysis ilayer_lzfse ${ILAYER_ZLIB} Threads::Threads)
target_include_directories(ilayer_analysis_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(ilayer_analysis_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME ilayer_analysis_test COMMAND ilayer_analysis_test)

add_executable(ilayer_loader_test loader_test.cpp)
target_link_libraries(ilayer_loader_test PRIVATE ilayer_loader ilayer_analysis ilayer_lzfse ${ILAYER_ZLIB} Threads::Threads)
target_include_directories(ilayer_loader_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../main/cpp)
target_compile_options(ilayer_loader_test PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME ilayer_loader_test COMMAND ilayer_loader_test)
