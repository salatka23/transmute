# The native target uses the Apple SDK. Only the test fixtures use LLVM's
# Windows target and COFF linker. No Windows SDK or system import libs.
add_library(win64_host
    src/win64/host/darwin/jit_arena.cpp
    src/win64/host/darwin/memory.cpp)
target_include_directories(win64_host PUBLIC src)
target_compile_options(win64_host PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    function(win64_test name file)
        add_executable(win64_${name} tests/win64/${file})
        target_link_libraries(win64_${name} PRIVATE ${ARGN})
        add_test(NAME win64_${name} COMMAND win64_${name})
        set_tests_properties(win64_${name} PROPERTIES TIMEOUT 30)
    endfunction()
    win64_test(memory_tests host/memory_tests.cpp win64_host)
    win64_test(jit_probe host/jit_probe.cpp win64_host)
    add_test(NAME win64_hardened_jit COMMAND sh
        "${PROJECT_SOURCE_DIR}/tests/win64/host/hardened_jit.sh"
        "$<TARGET_FILE:win64_jit_probe>" "${CMAKE_CURRENT_BINARY_DIR}")
    include(cmake/Win64Fixtures.cmake)
endif()
