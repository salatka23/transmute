set(WIN64_LLVM_DIR "${PROJECT_SOURCE_DIR}/artifacts/tools/llvm/bin" CACHE PATH
    "Directory of Windows cross tools (see scripts/win64/bootstrap-llvm.sh)")
foreach(program clang lld-link llvm-readobj llvm-objdump llvm-dlltool)
    string(REPLACE "-" "_" var "${program}")
    find_program(WIN64_${var} NAMES ${program} HINTS "${WIN64_LLVM_DIR}"
        /opt/homebrew/opt/llvm/bin /opt/homebrew/opt/lld/bin)
    if(NOT WIN64_${var})
        message(FATAL_ERROR "Missing ${program}. Run scripts/win64/bootstrap-llvm.sh or set WIN64_LLVM_DIR.")
    endif()
endforeach()

set(guest_source "${PROJECT_SOURCE_DIR}/tests/win64/fixtures")
set(guest_dir "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
file(MAKE_DIRECTORY "${guest_dir}")
function(win64_fixture name)
    cmake_parse_arguments(PE "DLL" "SOURCE;ENTRY;SUBSYSTEM" "LIBS;FLAGS;LINK_FLAGS;HEADERS" ${ARGN})
    if(NOT PE_SOURCE)
        set(PE_SOURCE "${guest_source}/${name}.c")
    endif()
    if(NOT PE_ENTRY)
        set(PE_ENTRY entry)
    endif()
    if(NOT PE_SUBSYSTEM)
        set(PE_SUBSYSTEM console)
    endif()
    set(output "${guest_dir}/${name}.exe")
    if(PE_DLL)
        set(output "${guest_dir}/${name}.dll")
        set(implib "${guest_dir}/${name}.lib")
        list(APPEND PE_LINK_FLAGS /dll "/implib:${implib}")
    endif()
    set(obj "${guest_dir}/${name}.obj")
    add_custom_command(OUTPUT "${output}" ${implib}
        BYPRODUCTS "${obj}"
        COMMAND "${WIN64_clang}" --target=x86_64-pc-windows-msvc -O2 -ffreestanding
            -fno-stack-protector -fno-builtin -nostdinc -Wall -Werror
            "-I${guest_source}" ${PE_FLAGS} -c "${PE_SOURCE}" -o "${obj}"
        COMMAND "${WIN64_lld_link}" /nologo /machine:x64 /nodefaultlib /timestamp:0
            "/entry:${PE_ENTRY}" "/subsystem:${PE_SUBSYSTEM}" "/out:${output}"
            ${PE_LINK_FLAGS} "${obj}" ${PE_LIBS}
        DEPENDS "${PE_SOURCE}" ${PE_HEADERS} ${PE_LIBS}
        VERBATIM)
    add_custom_target(win64_fixture_${name} ALL DEPENDS "${output}")
endfunction()

win64_fixture(compute)
add_test(NAME win64_pe_toolchain
    COMMAND "${WIN64_llvm_readobj}" --file-headers "${guest_dir}/compute.exe")
set_tests_properties(win64_pe_toolchain PROPERTIES
    PASS_REGULAR_EXPRESSION "IMAGE_FILE_MACHINE_AMD64.*Magic: 0x20B")
add_test(NAME win64_loader_linked COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/win64/loader/linked.py"
    "${WIN64_clang}" "${WIN64_lld_link}" "$<TARGET_FILE:win64_pe_tests>" "${CMAKE_CURRENT_BINARY_DIR}")

# Use the same compiler, source and optimizer flags on both sides.
set(kernel "${PROJECT_SOURCE_DIR}/tests/win64/bench/kernel.c")
win64_fixture(kernel SOURCE "${kernel}" FLAGS -fno-unroll-loops)
set(native_kernel "${CMAKE_CURRENT_BINARY_DIR}/kernel-arm64.o")
add_custom_command(OUTPUT "${native_kernel}"
    COMMAND "${WIN64_clang}" --target=arm64-apple-macos12.0 -O2 -ffreestanding
        -fno-stack-protector -fno-builtin -nostdinc -Wall -Werror -fno-unroll-loops
        -c "${kernel}" -o "${native_kernel}"
    DEPENDS "${kernel}" VERBATIM)
add_executable(win64_bench tests/win64/bench/bench.cpp "${native_kernel}")
target_link_libraries(win64_bench PRIVATE win64_engine win64_pe)
add_dependencies(win64_bench win64_fixture_kernel)
add_test(NAME win64_benchmark_checksum COMMAND win64_bench "${guest_dir}/kernel.exe" jit)
set_tests_properties(win64_benchmark_checksum PROPERTIES RUN_SERIAL TRUE TIMEOUT 60)
