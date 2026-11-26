add_executable(platform_tests test_main.cpp)
target_link_libraries(platform_tests PRIVATE miderhive_core)
target_compile_definitions(platform_tests PRIVATE MIDERHIVE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME platform_tests COMMAND platform_tests)
