cmake_minimum_required(VERSION 3.10)
project(hpack_tests)

if(NOT BUILD_TESTING)
    return()
endif()

# Find required packages
find_package(GTest REQUIRED)
find_package(Threads REQUIRED)

# Define CMAKE_BINARY_DIR for the test
add_definitions(-DCMAKE_BINARY_DIR="${CMAKE_BINARY_DIR}")

# Add test executable
add_executable(hpack_tests test_hpack.cc)
add_executable(hmount_tests test_hmount.cc)
add_executable(hcrypt_tests test_hcrypt.cc)
add_executable(capsule_format_tests test_capsule_format.cc)
add_executable(capsule_apps_tests test_capsule_apps.cc)

target_include_directories(capsule_format_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_include_directories(capsule_apps_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)

# Link against required libraries
target_link_libraries(hpack_tests
    gtest
    gtest_main
    pthread
    ziptool
    stdc++fs
)

if(HAVE_PACKAGE_SOURCE)
    target_compile_definitions(hpack_tests PRIVATE HAVE_PACKAGE_SOURCE=1)
endif()

target_link_libraries(hmount_tests
    gtest
    gtest_main
    pthread
    stdc++fs
)

target_link_libraries(hcrypt_tests
    gtest
    gtest_main
    pthread
    stdc++fs
    crypto
)

target_link_libraries(capsule_format_tests
    gtest
    gtest_main
    pthread
    ziptool
    stdc++fs
)

target_link_libraries(capsule_apps_tests
    gtest
    gtest_main
    pthread
    stdc++fs
)

# Add dependencies to ensure executables are built first
add_dependencies(hpack_tests hpack hunpack)
add_dependencies(hmount_tests hpack hmount)
add_dependencies(hcrypt_tests hcrypt)
add_dependencies(capsule_format_tests ziptool)
add_dependencies(capsule_apps_tests capsule capsulefs rpack)

# Register the test with CTest
add_test(NAME hpack_tests COMMAND ${CMAKE_CURRENT_BINARY_DIR}/hpack_tests)
add_test(NAME hmount_tests COMMAND ${CMAKE_CURRENT_BINARY_DIR}/hmount_tests)
add_test(NAME hcrypt_tests COMMAND ${CMAKE_CURRENT_BINARY_DIR}/hcrypt_tests)
add_test(NAME capsule_format_tests COMMAND ${CMAKE_CURRENT_BINARY_DIR}/capsule_format_tests)
add_test(NAME capsule_apps_tests COMMAND ${CMAKE_CURRENT_BINARY_DIR}/capsule_apps_tests)
add_test(NAME hpackctl_go_tests
    COMMAND ${GO_EXECUTABLE} test
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/go/hpackctl
)

# Set test properties
set_tests_properties(hpack_tests PROPERTIES
    ENVIRONMENT "GTEST_COLOR=1"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(hmount_tests PROPERTIES
    ENVIRONMENT "GTEST_COLOR=1"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(hcrypt_tests PROPERTIES
    ENVIRONMENT "GTEST_COLOR=1"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(capsule_format_tests PROPERTIES
    ENVIRONMENT "GTEST_COLOR=1"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
)

set_tests_properties(capsule_apps_tests PROPERTIES
    ENVIRONMENT "GTEST_COLOR=1"
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
) 