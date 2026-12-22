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
    cmake_parse_arguments(PE "DLL;NOENTRY" "SOURCE;ENTRY;SUBSYSTEM" "LIBS;FLAGS;LINK_FLAGS;HEADERS" ${ARGN})
    if(NOT PE_SOURCE)
        set(PE_SOURCE "${guest_source}/${name}.c")
    endif()
    if(PE_NOENTRY)
        if(NOT PE_DLL OR PE_ENTRY)
            message(FATAL_ERROR "NOENTRY needs a DLL without an explicit entry")
        endif()
        set(entry_arg /noentry)
    elseif(PE_ENTRY)
        set(entry_arg "/entry:${PE_ENTRY}")
    else()
        set(entry_arg /entry:entry)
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
            "${entry_arg}" "/subsystem:${PE_SUBSYSTEM}" "/out:${output}"
            ${PE_LINK_FLAGS} "${obj}" ${PE_LIBS}
        DEPENDS "${PE_SOURCE}" ${PE_HEADERS} ${PE_LIBS}
        VERBATIM)
    add_custom_target(win64_fixture_${name} ALL DEPENDS "${output}")
endfunction()

win64_fixture(compute)

set(managed_tests "${PROJECT_SOURCE_DIR}/tests/win64/managed")
set(managed_build "${PROJECT_SOURCE_DIR}/scripts/win64/managed/build.py")
set(managed_dir "${guest_dir}/managed")
set(managed_outputs "${managed_dir}/managed.exe" "${managed_dir}/managed-direct.exe" "${managed_dir}/bridge.dll")
add_custom_command(OUTPUT ${managed_outputs}
    COMMAND "${Python3_EXECUTABLE}" -B "${managed_build}" --clang "${WIN64_clang}"
        --lld-link "${WIN64_lld_link}" --dlltool "${WIN64_llvm_dlltool}" --output "${managed_dir}"
    DEPENDS "${managed_build}" "${managed_tests}/entry.s" "${managed_tests}/mscoree.def"
        "${managed_tests}/bridge.c" "${managed_tests}/program.py"
    VERBATIM)
add_custom_target(win64_fixture_managed ALL DEPENDS ${managed_outputs})
add_executable(win64_managed_tests "${managed_tests}/managed_tests.cpp")
target_link_libraries(win64_managed_tests PRIVATE win64_managed)
target_compile_options(win64_managed_tests PRIVATE -Wall -Wextra -Wpedantic)
add_dependencies(win64_managed_tests win64_fixture_managed)
add_test(NAME win64_managed_tests COMMAND win64_managed_tests "${managed_dir}/managed.exe")
add_test(NAME win64_m6_managed COMMAND "${Python3_EXECUTABLE}" -B "${managed_tests}/integration.py"
    "$<TARGET_FILE:transmute-win64>" "${managed_dir}")
set_tests_properties(win64_managed_tests win64_m6_managed PROPERTIES TIMEOUT 60)

add_executable(win64_managed_heap_tests "${managed_tests}/heap_tests.cpp")
target_link_libraries(win64_managed_heap_tests PRIVATE win64_managed)
target_compile_options(win64_managed_heap_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME win64_managed_heap_tests COMMAND win64_managed_heap_tests)
set_tests_properties(win64_managed_heap_tests PROPERTIES TIMEOUT 60)

# Build the same dependency as a freestanding PE for the guest and as a
# native dylib for the independent oracle. Keep their search paths separate.
win64_fixture(interop DLL NOENTRY SOURCE "${managed_tests}/interop.c")
enable_language(C)
add_library(win64_interop_oracle SHARED "${managed_tests}/interop.c")
set_target_properties(win64_interop_oracle PROPERTIES
    OUTPUT_NAME interop LIBRARY_OUTPUT_DIRECTORY "${guest_dir}")
target_compile_options(win64_interop_oracle PRIVATE -O2 -Wall -Werror)

# Mono is a test-only cross compiler and independent managed oracle.
set(WIN64_MCS_DIR "${PROJECT_SOURCE_DIR}/artifacts/tools/mcs" CACHE PATH
    "Optional C# test compiler (see scripts/win64/bootstrap-mcs.sh)")
foreach(program Polynomial Primitives Statics Generics Classes Exceptions Faults Delegates LibraryClient Structs Collection Lists Arrays Strings Dictionaries Report Encodings Paths Streams Binary Linq Interop Reflection Async Tasks Ledger Checked FileStreams Enums ArrayLists Comparison Packed Diagnostics TextStreams BinaryText)
    add_test(NAME win64_csharp_${program}
        COMMAND "${Python3_EXECUTABLE}" -B "${managed_tests}/compiler.py"
            "$<TARGET_FILE:transmute-win64>" "${WIN64_MCS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "${program}")
    set_tests_properties(win64_csharp_${program} PROPERTIES TIMEOUT 100 SKIP_RETURN_CODE 77)
endforeach()

set(WIN64_LZMA_CS_DIR "${PROJECT_SOURCE_DIR}/artifacts/win64/lzma-cs/CS/7zip" CACHE PATH
    "Optional publisher LZMA SDK C# sources (scripts/win64/fetch-lzma-cs.sh)")
add_test(NAME win64_csharp_lzma
    COMMAND "${Python3_EXECUTABLE}" -B "${managed_tests}/lzma_cli.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_MCS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "${WIN64_LZMA_CS_DIR}")
set_tests_properties(win64_csharp_lzma PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)

set(WIN64_SHARPZIP_CS_DIR "${PROJECT_SOURCE_DIR}/artifacts/win64/sharpzip-cs" CACHE PATH
    "Optional publisher SharpZipLib C# sources (scripts/win64/fetch-sharpzip-cs.sh)")
add_test(NAME win64_csharp_sharpzip
    COMMAND "${Python3_EXECUTABLE}" -B "${managed_tests}/sharpzip_cli.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_MCS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}" "${WIN64_SHARPZIP_CS_DIR}")
set_tests_properties(win64_csharp_sharpzip PROPERTIES TIMEOUT 240 SKIP_RETURN_CODE 77)

add_test(NAME win64_private_assembly
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/win64/runtime/assembly.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_clang}" "${WIN64_lld_link}"
        "${WIN64_llvm_dlltool}" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_private_assembly PROPERTIES TIMEOUT 65)
add_test(NAME win64_loader_datafile
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/win64/loader/datafile.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_clang}" "${WIN64_lld_link}" "${WIN64_llvm_dlltool}"
        "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_loader_datafile PROPERTIES TIMEOUT 65)
add_test(NAME win64_loader_beside
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/win64/loader/beside.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_clang}" "${WIN64_lld_link}" "${WIN64_llvm_dlltool}"
        "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_loader_beside PROPERTIES TIMEOUT 65)
add_test(NAME win64_loader_lifecycle
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/win64/loader/lifecycle.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_clang}" "${WIN64_lld_link}" "${WIN64_llvm_dlltool}"
        "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_loader_lifecycle PROPERTIES TIMEOUT 65)
add_test(NAME win64_pe_toolchain
    COMMAND "${WIN64_llvm_readobj}" --file-headers "${guest_dir}/compute.exe")
set_tests_properties(win64_pe_toolchain PROPERTIES
    PASS_REGULAR_EXPRESSION "IMAGE_FILE_MACHINE_AMD64.*Magic: 0x20B")
add_test(NAME win64_loader_linked COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/win64/loader/linked.py"
    "${WIN64_clang}" "${WIN64_lld_link}" "$<TARGET_FILE:win64_pe_tests>" "${CMAKE_CURRENT_BINARY_DIR}")

# Use the same compiler, source and optimizer flags on both sides.
set(bench_dir "${PROJECT_SOURCE_DIR}/tests/win64/bench")
win64_fixture(kernel SOURCE "${bench_dir}/kernel.c" FLAGS -fno-unroll-loops)
win64_fixture(suite SOURCE "${bench_dir}/suite.c" ENTRY suite FLAGS -fno-unroll-loops)
set(fp_options -fno-vectorize -fno-slp-vectorize -ffp-contract=off)
win64_fixture(fp SOURCE "${bench_dir}/fp.c" ENTRY fp
    FLAGS -fno-unroll-loops ${fp_options} -mavx2 -mfma)
set(native_objects)
foreach(kernel kernel suite fp)
    set(native_options)
    if(kernel STREQUAL "fp")
        set(native_options ${fp_options})
    endif()
    set(native_object "${CMAKE_CURRENT_BINARY_DIR}/${kernel}-arm64.o")
    add_custom_command(OUTPUT "${native_object}"
        COMMAND "${WIN64_clang}" "--target=arm64-apple-macos${CMAKE_OSX_DEPLOYMENT_TARGET}" -O2 -ffreestanding
            -fno-stack-protector -fno-builtin -nostdinc -Wall -Werror -fno-unroll-loops
            ${native_options} -c "${bench_dir}/${kernel}.c" -o "${native_object}"
        DEPENDS "${bench_dir}/${kernel}.c" VERBATIM)
    list(APPEND native_objects "${native_object}")
endforeach()
add_executable(win64_bench tests/win64/bench/bench.cpp ${native_objects})
target_link_libraries(win64_bench PRIVATE win64_engine win64_pe)
add_dependencies(win64_bench win64_fixture_kernel win64_fixture_suite win64_fixture_fp)
add_test(NAME win64_benchmark_checksum COMMAND "${Python3_EXECUTABLE}" -B
    "${bench_dir}/check.py" "$<TARGET_FILE:win64_bench>" "${guest_dir}")
set_tests_properties(win64_benchmark_checksum PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)

function(win64_import_library name)
    set(def "${guest_source}/${name}.def")
    if(ARGC GREATER 1)
        set(def "${ARGV1}/${name}.def")
    endif()
    add_custom_command(OUTPUT "${guest_dir}/${name}.lib"
        COMMAND "${WIN64_llvm_dlltool}" -m i386:x86-64 -d "${def}"
            -l "${guest_dir}/${name}.lib"
        DEPENDS "${def}" VERBATIM)
endfunction()

function(win64_integration name fixture)
    add_test(NAME win64_${name} COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/win64/integration.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/${fixture}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_${name} PROPERTIES TIMEOUT 60)
endfunction()

win64_import_library(kernel32)
set(api_header "${guest_source}/api.h")
set(kernel_lib "${guest_dir}/kernel32.lib")
win64_fixture(managed_redirect SOURCE "${managed_tests}/managed_redirect.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")

set(loopback_tests "${PROJECT_SOURCE_DIR}/tests/win64/loopback")
win64_import_library(loopback_kernel32 "${loopback_tests}")
win64_import_library(loopback_ws2_32 "${loopback_tests}")
win64_fixture(loopback SOURCE "${loopback_tests}/loopback.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/loopback_kernel32.lib" "${guest_dir}/loopback_ws2_32.lib")
add_test(NAME win64_m4_loopback COMMAND "${Python3_EXECUTABLE}" -B "${loopback_tests}/verify.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/loopback.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_loopback PROPERTIES TIMEOUT 60)
# Two processes: the private network spans a process tree.
win64_import_library(peers_kernel32 "${loopback_tests}")
win64_fixture(peers SOURCE "${loopback_tests}/peers.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/peers_kernel32.lib" "${guest_dir}/loopback_ws2_32.lib")
add_test(NAME win64_m4_loopback_peers COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/compat/run_in_prefix.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/peers.exe" peers.exe "loopback TCP across two processes OK")
set_tests_properties(win64_m4_loopback_peers PROPERTIES TIMEOUT 120)
win64_import_library(datagrams "${loopback_tests}")
win64_fixture(datagrams SOURCE "${loopback_tests}/datagrams.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/loopback_kernel32.lib" "${guest_dir}/datagrams.lib")
add_test(NAME win64_m4_datagrams COMMAND "${Python3_EXECUTABLE}" -B "${loopback_tests}/datagrams.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/datagrams.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_datagrams PROPERTIES TIMEOUT 60)

win64_fixture(math64 DLL ENTRY DllMain HEADERS "${api_header}" "${guest_source}/math64.def"
    LINK_FLAGS "/def:${guest_source}/math64.def" /base:0x140000000)
win64_fixture(late64 DLL ENTRY DllMain HEADERS "${api_header}")
win64_fixture(modules LIBS "${kernel_lib}" "${guest_dir}/math64.lib" HEADERS "${api_header}")
add_dependencies(win64_fixture_modules win64_fixture_late64)
win64_integration(m2_modules modules)
set(nls "${PROJECT_SOURCE_DIR}/tests/win64/nls")
win64_import_library(locale_formats_kernel32 "${nls}")
win64_fixture(locale_formats SOURCE "${nls}/locale_formats.c" HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/locale_formats_kernel32.lib")
add_test(NAME win64_nls_formats COMMAND "${Python3_EXECUTABLE}" -B "${nls}/locale_formats.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/locale_formats.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_nls_formats PROPERTIES TIMEOUT 50)

win64_import_library(delay_optional)
win64_fixture(delay HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/late64.lib" "${guest_dir}/delay_optional.lib"
    LINK_FLAGS /delayload:late64.dll /delayload:delay_optional.dll)
win64_integration(m2_delay delay)
set(media_tests "${PROJECT_SOURCE_DIR}/tests/win64/multimedia")
win64_import_library(multimedia_kernel32 "${media_tests}")
win64_import_library(multimedia_winmm "${media_tests}")
win64_fixture(multimedia SOURCE "${media_tests}/multimedia.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/multimedia_kernel32.lib" "${guest_dir}/multimedia_winmm.lib")
add_test(NAME win64_m6_multimedia COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/verify.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/multimedia.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_multimedia PROPERTIES TIMEOUT 60)
win64_fixture(media_files SOURCE "${media_tests}/files.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_files COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/files.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_files.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_files PROPERTIES TIMEOUT 120)
win64_fixture(media_mpeg SOURCE "${media_tests}/mpeg.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_mpeg COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/mpeg.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_mpeg.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_mpeg PROPERTIES TIMEOUT 120)
win64_fixture(media_mp3 SOURCE "${media_tests}/mp3.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_mp3 COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/mp3.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_mp3.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_mp3 PROPERTIES TIMEOUT 120)
win64_fixture(media_input SOURCE "${media_tests}/input.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_input COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/input.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_input.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_input PROPERTIES TIMEOUT 60)
win64_fixture(media_devices SOURCE "${media_tests}/devices.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_devices COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/devices.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_devices.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_devices PROPERTIES TIMEOUT 240)
win64_fixture(media_foundation SOURCE "${media_tests}/foundation.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_foundation COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/foundation.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_foundation.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_foundation PROPERTIES TIMEOUT 120)
win64_fixture(media_codecs SOURCE "${media_tests}/codecs.c" HEADERS "${api_header}" "${media_tests}/samples.h" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_codecs COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/codecs.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_codecs.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_codecs PROPERTIES TIMEOUT 180)
win64_fixture(media_record SOURCE "${media_tests}/record.c" HEADERS "${api_header}" "${media_tests}/samples.h" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_record COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/record.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_record.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_record PROPERTIES TIMEOUT 240)
win64_fixture(media_play SOURCE "${media_tests}/play.c" HEADERS "${api_header}" "${media_tests}/samples.h" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_play COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/play.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_play.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_play PROPERTIES TIMEOUT 240)
win64_fixture(media_web SOURCE "${media_tests}/web.c" HEADERS "${api_header}" "${media_tests}/samples.h" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_web COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/web.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_web.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_web PROPERTIES TIMEOUT 240)
win64_fixture(media_directshow SOURCE "${media_tests}/directshow.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_directshow COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/directshow.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_directshow.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_directshow PROPERTIES TIMEOUT 240)
win64_fixture(media_evr SOURCE "${media_tests}/evr.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_evr COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/evr.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_evr.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_evr PROPERTIES TIMEOUT 240)
win64_fixture(media_amstream SOURCE "${media_tests}/amstream.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_amstream COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/amstream.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_amstream.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_amstream PROPERTIES TIMEOUT 240)
win64_fixture(media_dsound SOURCE "${media_tests}/dsound.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_dsound COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/dsound.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_dsound.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_dsound PROPERTIES TIMEOUT 120)
win64_fixture(media_xaudio2 SOURCE "${media_tests}/xaudio2.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_xaudio2 COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/xaudio2.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_xaudio2.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_xaudio2 PROPERTIES TIMEOUT 120)
win64_fixture(media_wasapi SOURCE "${media_tests}/wasapi.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_wasapi COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/wasapi.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_wasapi.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_wasapi PROPERTIES TIMEOUT 120)
win64_fixture(media_midi SOURCE "${media_tests}/midi.c" HEADERS "${api_header}" LIBS "${kernel_lib}")
add_test(NAME win64_m6_media_midi COMMAND "${Python3_EXECUTABLE}" -B "${media_tests}/midi.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/media_midi.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_media_midi PROPERTIES TIMEOUT 240)

win64_fixture(nested HEADERS "${api_header}" LIBS "${kernel_lib}")
add_dependencies(win64_fixture_nested win64_fixture_late64 win64_fixture_math64)
add_test(NAME win64_m2_nested
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/win64/loader/nested.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/nested.exe" "${guest_dir}/late64.dll"
        "${guest_dir}/math64.dll" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m2_nested PROPERTIES TIMEOUT 40)
win64_import_library(bad_import)
win64_fixture(system_exports HEADERS "${api_header}" LIBS "${kernel_lib}" "${guest_dir}/bad_import.lib")
win64_integration(m2_system_exports system_exports)
add_test(NAME win64_m2_wrong_dll
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/win64/loader/wrong_dll.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/system_exports.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m2_wrong_dll PROPERTIES TIMEOUT 40)
add_test(NAME win64_m2_imports
    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/win64/loader/imports.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}" "${WIN64_llvm_readobj}" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m2_imports PROPERTIES TIMEOUT 40)

win64_fixture(release_worker DLL ENTRY DllMain HEADERS "${api_header}")
win64_fixture(release_thread HEADERS "${api_header}" LIBS "${kernel_lib}")
add_dependencies(win64_fixture_release_thread win64_fixture_release_worker)
win64_integration(m3_release_thread release_thread)

# Compile the original FX self-modification program with local declarations.
# Keep the corpus itself and the existing Windows toolchain untouched.
set(fx_source "${PROJECT_SOURCE_DIR}/tests/fx/corpus/src/jit_smc.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${fx_source}")
file(READ "${fx_source}" smc)
string(REGEX REPLACE "#include <[^>]+>" "" smc "${smc}")
file(GENERATE OUTPUT "${guest_dir}/jit_smc.c" CONTENT "#include \"fx_compat.h\"\n${smc}")
win64_import_library(msvcrt)
set(crt_lib "${guest_dir}/msvcrt.lib")
win64_fixture(dll_exit DLL ENTRY DllMain LIBS "${crt_lib}" HEADERS "${api_header}")
win64_fixture(exit_table LIBS "${kernel_lib}" HEADERS "${api_header}")
add_dependencies(win64_fixture_exit_table win64_fixture_dll_exit)
win64_integration(m2_exit_table exit_table)
win64_import_library(process_exit_crt)
win64_import_library(process_exit_kernel)
win64_fixture(exit_observer DLL ENTRY DllMain LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_fixture(process_exit LIBS "${kernel_lib}" "${guest_dir}/process_exit_crt.lib"
    "${guest_dir}/process_exit_kernel.lib" "${guest_dir}/exit_observer.lib" HEADERS "${api_header}")
add_test(NAME win64_m3_process_exit COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/runtime/process_exit.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/process_exit.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m3_process_exit PROPERTIES TIMEOUT 45)
win64_fixture(child_snapshot LIBS "${kernel_lib}" HEADERS "${api_header}")
add_test(NAME win64_m4_child_snapshot COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/runtime/child_snapshot.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/child_snapshot.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_child_snapshot PROPERTIES TIMEOUT 65)
win64_fixture(child_thread LIBS "${kernel_lib}" "${guest_dir}/process_exit_kernel.lib" HEADERS "${api_header}")
add_test(NAME win64_m4_child_thread COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/runtime/child_thread.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/child_thread.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_child_thread PROPERTIES TIMEOUT 40)
win64_fixture(crt_cmdline LIBS "${kernel_lib}" "${crt_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_cmdline crt_cmdline)
win64_fixture(crt_versions LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_versions crt_versions)
win64_fixture(crt_startup LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_startup crt_startup)
win64_fixture(crt_strings LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_strings crt_strings)
win64_fixture(crt_numbers LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_numbers crt_numbers)
set(ucrt_strings_tests "${PROJECT_SOURCE_DIR}/tests/win64/ucrt_strings")
win64_import_library(ucrt_strings_kernel32 "${ucrt_strings_tests}")
win64_import_library(ucrt_strings_ucrtbase "${ucrt_strings_tests}")
win64_fixture(ucrt_strings SOURCE "${ucrt_strings_tests}/ucrt_strings.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/ucrt_strings_kernel32.lib" "${guest_dir}/ucrt_strings_ucrtbase.lib")
add_test(NAME win64_ucrt_strings COMMAND "${Python3_EXECUTABLE}" -B "${ucrt_strings_tests}/ucrt_strings.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/ucrt_strings.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_ucrt_strings PROPERTIES TIMEOUT 60)

win64_fixture(processor LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_processor processor)
win64_fixture(crt_float LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_float crt_float)
win64_fixture(crt_env LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_env crt_env)
win64_fixture(desktop_services LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_desktop_services desktop_services)
set(ucrt_format_tests "${PROJECT_SOURCE_DIR}/tests/win64/ucrt_format")
win64_import_library(ucrt_format_kernel32 "${ucrt_format_tests}")
win64_import_library(ucrt_format_ucrtbase "${ucrt_format_tests}")
win64_fixture(ucrt_format SOURCE "${ucrt_format_tests}/ucrt_format.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/ucrt_format_kernel32.lib" "${guest_dir}/ucrt_format_ucrtbase.lib")
add_test(NAME win64_ucrt_format COMMAND "${Python3_EXECUTABLE}" -B "${ucrt_format_tests}/verify.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/ucrt_format.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_ucrt_format PROPERTIES TIMEOUT 60)

win64_fixture(thread_times LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_thread_times thread_times)
win64_fixture(tso_order LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_tso_order tso_order)
win64_fixture(thread_handles LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_thread_handles thread_handles)
win64_fixture(thread_context LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_thread_context thread_context)
win64_fixture(bool_width LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_bool_width bool_width)
win64_fixture(snapshots LIBS "${kernel_lib}" HEADERS "${api_header}")
add_dependencies(win64_fixture_snapshots win64_fixture_late64)
win64_integration(m2_snapshots snapshots)
win64_fixture(psapi LIBS "${kernel_lib}" HEADERS "${api_header}")
add_dependencies(win64_fixture_psapi win64_fixture_late64)
win64_integration(m2_psapi psapi)
win64_fixture(descriptor LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_descriptor descriptor)
win64_fixture(type_names LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_type_names type_names)
win64_fixture(crt_collections LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_crt_collections crt_collections)
win64_import_library(dup_kernel)
win64_fixture(duplicate_disk LIBS "${kernel_lib}" "${guest_dir}/dup_kernel.lib" HEADERS "${api_header}")
win64_integration(m2_duplicate_disk duplicate_disk)
win64_fixture(nt_close LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m2_nt_close nt_close)
win64_import_library(msvcp_sync)
win64_fixture(stl_sync LIBS "${kernel_lib}" "${guest_dir}/msvcp_sync.lib" HEADERS "${api_header}")
win64_integration(m3_stl_sync stl_sync)
win64_fixture(jit_smc SOURCE "${guest_dir}/jit_smc.c" ENTRY main LIBS "${kernel_lib}" "${crt_lib}"
    HEADERS "${api_header}" "${guest_source}/fx_compat.h")
win64_fixture(seh LIBS "${kernel_lib}" "${crt_lib}" HEADERS "${api_header}"
    FLAGS -fms-extensions -funwind-tables -fexceptions -fasync-exceptions)
win64_fixture(file_io LIBS "${kernel_lib}" HEADERS "${api_header}"
    FLAGS -fno-vectorize -fno-slp-vectorize -fno-unroll-loops)
win64_integration(m3_jit_smc jit_smc)
win64_integration(m3_seh seh)
win64_fixture(rmw SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/x64/rmw.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(rmw_exception rmw)
win64_fixture(targets SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/x64/targets.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(targets_exception targets)
win64_fixture(umip SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/x64/umip.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(umip_exception umip)
win64_fixture(seh_callback LIBS "${kernel_lib}" "${crt_lib}" HEADERS "${api_header}"
    FLAGS -fms-extensions -funwind-tables -fexceptions -fasync-exceptions)
win64_integration(m3_seh_callback seh_callback)
win64_import_library(stack_kernel)
win64_import_library(stack_crt)
win64_fixture(stack_guard LIBS "${kernel_lib}" "${crt_lib}"
    "${guest_dir}/stack_kernel.lib" "${guest_dir}/stack_crt.lib" HEADERS "${api_header}"
    FLAGS -fms-extensions -funwind-tables -fexceptions -fasync-exceptions)
win64_integration(m3_stack_guard stack_guard)
win64_import_library(nt_io)
win64_import_library(io_kernel)
win64_fixture(nt_io LIBS "${kernel_lib}" "${guest_dir}/nt_io.lib" "${guest_dir}/io_kernel.lib"
    HEADERS "${api_header}")
win64_integration(m3_nt_io nt_io)
win64_import_library(identity_kernel)
win64_fixture(guest_identity LIBS "${kernel_lib}" "${guest_dir}/identity_kernel.lib" HEADERS "${api_header}")
win64_integration(m2_guest_identity guest_identity)
win64_import_library(timers_kernel)
win64_fixture(wait_timer LIBS "${kernel_lib}" "${guest_dir}/timers_kernel.lib" HEADERS "${api_header}")
win64_integration(m3_wait_timer wait_timer)
set(abi_tests "${PROJECT_SOURCE_DIR}/tests/win64/abi")
add_executable(win64_callback_fp "${abi_tests}/callback_fp.cpp")
target_compile_options(win64_callback_fp PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(win64_callback_fp PRIVATE win64_engine)
add_test(NAME win64_callback_fp COMMAND win64_callback_fp)
win64_import_library(cxx_vcr "${abi_tests}")
win64_fixture(cxx_eh SOURCE "${abi_tests}/cxx_eh.cpp"
    LIBS "${kernel_lib}" "${guest_dir}/cxx_vcr.lib" HEADERS "${api_header}"
    FLAGS -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions)
win64_integration(m3_cxx_eh cxx_eh)
add_executable(win64_scopes_native "${abi_tests}/cxx_scopes.cpp")
target_compile_features(win64_scopes_native PRIVATE cxx_std_20)
foreach(level 0 2)
    win64_fixture(cxx_scopes_O${level} SOURCE "${abi_tests}/cxx_scopes.cpp"
        LIBS "${kernel_lib}" "${guest_dir}/cxx_vcr.lib" HEADERS "${api_header}"
        FLAGS -O${level} -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions)
    add_test(NAME win64_m3_cxx_scopes_O${level} COMMAND "${Python3_EXECUTABLE}" -B
        "${abi_tests}/cxx_scopes.py" "$<TARGET_FILE:transmute-win64>" "$<TARGET_FILE:win64_scopes_native>"
        "${guest_dir}/cxx_scopes_O${level}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_m3_cxx_scopes_O${level} PROPERTIES TIMEOUT 60)
endforeach()
win64_fixture(cxx_nested SOURCE "${abi_tests}/cxx_nested.cpp"
    LIBS "${kernel_lib}" "${guest_dir}/cxx_vcr.lib" HEADERS "${api_header}"
    FLAGS -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions)
add_test(NAME win64_m3_cxx_nested COMMAND "${Python3_EXECUTABLE}" -B "${abi_tests}/cxx_nested.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/cxx_nested.exe" "${CMAKE_CURRENT_BINARY_DIR}")
win64_fixture(cxx_unoptimized SOURCE "${abi_tests}/cxx_nested.cpp"
    LIBS "${kernel_lib}" "${guest_dir}/cxx_vcr.lib" HEADERS "${api_header}"
    FLAGS -O0 -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions)
add_test(NAME win64_m3_cxx_unoptimized COMMAND "${Python3_EXECUTABLE}" -B "${abi_tests}/cxx_nested.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/cxx_unoptimized.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m3_cxx_nested win64_m3_cxx_unoptimized PROPERTIES TIMEOUT 35)
win64_fixture(cxx_sender DLL ENTRY DllMain SOURCE "${abi_tests}/cxx_sender.cpp"
    LIBS "${guest_dir}/cxx_vcr.lib" HEADERS "${api_header}" "${abi_tests}/cxx_packet.hpp"
    FLAGS -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions
    LINK_FLAGS /base:0x140000000)
win64_fixture(cxx_client SOURCE "${abi_tests}/cxx_client.cpp"
    LIBS "${kernel_lib}" "${guest_dir}/cxx_vcr.lib" "${guest_dir}/cxx_sender.lib"
    HEADERS "${api_header}" "${abi_tests}/cxx_packet.hpp"
    FLAGS -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions)
win64_integration(m3_cxx_dll cxx_client)
win64_import_library(cxx_dispatch "${abi_tests}")
win64_import_library(cxx_crt "${abi_tests}")
win64_fixture(cxx_runtime SOURCE "${abi_tests}/cxx_runtime.cpp"
    LIBS "${kernel_lib}" "${guest_dir}/cxx_dispatch.lib" "${guest_dir}/cxx_crt.lib"
    HEADERS "${api_header}" FLAGS -std=c++20 -fno-rtti -funwind-tables -fexceptions -fcxx-exceptions)
add_test(NAME win64_m3_cxx_runtime COMMAND "${Python3_EXECUTABLE}" -B "${abi_tests}/cxx_runtime.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/cxx_runtime.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m3_cxx_runtime PROPERTIES TIMEOUT 35)
win64_fixture(unwind SOURCE "${guest_source}/unwind.S" LIBS "${kernel_lib}" FLAGS -Qunused-arguments)
win64_integration(m3_unwind unwind)
win64_fixture(consolidate SOURCE "${guest_source}/consolidate.S" LIBS "${kernel_lib}" FLAGS -Qunused-arguments)
win64_integration(m3_consolidate consolidate)
win64_fixture(target_context SOURCE "${guest_source}/target_context.S" LIBS "${kernel_lib}" FLAGS -Qunused-arguments)
win64_integration(m3_target_context target_context)
win64_fixture(foreign_unwind SOURCE "${guest_source}/foreign_unwind.S" LIBS "${kernel_lib}" FLAGS -Qunused-arguments)
win64_integration(m3_foreign_unwind foreign_unwind)
win64_import_library(jump_crt)
win64_import_library(jump_vcr)
win64_fixture(jump SOURCE "${guest_source}/jump.S" FLAGS -Qunused-arguments
    LIBS "${kernel_lib}" "${guest_dir}/jump_crt.lib" "${guest_dir}/jump_vcr.lib")
add_test(NAME win64_m3_jump COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/abi/jump.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/jump.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m3_jump PROPERTIES TIMEOUT 45)
win64_fixture(filters LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m3_filters filters)
win64_fixture(crt_signals LIBS "${kernel_lib}" HEADERS "${api_header}")
add_test(NAME win64_m3_crt_signals COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/runtime/signals.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/crt_signals.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m3_crt_signals PROPERTIES TIMEOUT 40)
win64_fixture(context SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/abi/context.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}" FLAGS -mavx)
win64_integration(x87_context context)
win64_fixture(step SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/abi/step.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(m3_step step)
win64_fixture(fastfail SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/abi/fastfail.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
add_test(NAME win64_fastfail COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tests/win64/abi/fastfail.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/fastfail.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_fastfail PROPERTIES TIMEOUT 60)
win64_integration(m3_file_io file_io)
win64_fixture(threads_tls LIBS "${kernel_lib}" HEADERS "${api_header}"
    FLAGS -fno-unroll-loops LINK_FLAGS /include:_tls_used)
win64_integration(m3_threads_tls threads_tls)
win64_import_library(attach_lock_kernel32 "${PROJECT_SOURCE_DIR}/tests/win64/fixtures")
win64_fixture(attach_lock LIBS "${kernel_lib}" "${guest_dir}/attach_lock_kernel32.lib" HEADERS "${api_header}" LINK_FLAGS /include:_tls_used)
win64_integration(m3_attach_lock attach_lock)
add_test(NAME win64_m3_hardened_smc COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/win64/integration.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/jit_smc.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "${PROJECT_SOURCE_DIR}/tests/win64/host/hardened_jit.sh")
set_tests_properties(win64_m3_hardened_smc PROPERTIES TIMEOUT 60)

foreach(program child launcher detached)
    win64_fixture(${program} SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/runtime/${program}.c"
        LIBS "${kernel_lib}" HEADERS "${api_header}"
        FLAGS -fno-vectorize -fno-slp-vectorize -fno-unroll-loops)
endforeach()
add_test(NAME win64_m4_processes COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/win64/runtime/processes.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/launcher.exe" "${guest_dir}/child.exe"
    "${guest_dir}/detached.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_processes PROPERTIES TIMEOUT 50)

set(WIN64_RIPGREP "${PROJECT_SOURCE_DIR}/artifacts/win64/ripgrep/rg.exe" CACHE FILEPATH
    "Optional Windows x64 ripgrep 16.0.0 from scripts/win64/fetch-ripgrep.sh")
foreach(mode interp jit)
    add_test(NAME win64_m4_ripgrep_${mode} COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/corpus/ripgrep.py" "$<TARGET_FILE:transmute-win64>"
        --exe "${WIN64_RIPGREP}" --engine "${mode}")
    set_tests_properties(win64_m4_ripgrep_${mode} PROPERTIES TIMEOUT 250 SKIP_RETURN_CODE 77)
endforeach()

# Unmodified third-party programs from scripts/win64/fetch-survey.sh.
foreach(mode interp jit)
    add_test(NAME win64_survey_${mode} COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/corpus/survey.py" "$<TARGET_FILE:transmute-win64>"
        --engine "${mode}" --ripgrep "${WIN64_RIPGREP}")
    set_tests_properties(win64_survey_${mode} PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77)
endforeach()

# Wine's conformance tests, built as black-box programs by scripts/win64/fetch-winetest.sh.
# The default entry runs the baseline's quick subset; both fail only on regressions.
set(WIN64_WINETEST_BIN "${PROJECT_SOURCE_DIR}/artifacts/win64/winetest/bin" CACHE PATH
    "Wine test programs from scripts/win64/fetch-winetest.sh")
set(winetest_command "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/scripts/win64/winetest.py"
    "$<TARGET_FILE:transmute-win64>" --bin "${WIN64_WINETEST_BIN}"
    --compare "${PROJECT_SOURCE_DIR}/tests/win64/winetest/baseline.json")
add_test(NAME win64_winetest COMMAND ${winetest_command} --quick --timeout 60)
set_tests_properties(win64_winetest PROPERTIES TIMEOUT 900 SKIP_RETURN_CODE 77 LABELS winetest)
option(WIN64_WINETEST_FULL "Register the full Wine conformance run (label winetest-full, about five minutes with four workers)" OFF)
set(WIN64_WINETEST_JOBS 4 CACHE STRING "Parallel units for win64_winetest_full")
if(WIN64_WINETEST_FULL)
    add_test(NAME win64_winetest_full COMMAND ${winetest_command} -j "${WIN64_WINETEST_JOBS}"
        --json "${CMAKE_CURRENT_BINARY_DIR}/winetest-results.json")
    set_tests_properties(win64_winetest_full PROPERTIES TIMEOUT 14400 SKIP_RETURN_CODE 77
        LABELS winetest-full RUN_SERIAL TRUE)
endif()

set(WIN64_NATIVE_RG "" CACHE FILEPATH "Optional ARM64 ripgrep 16.0.0 for paired application checks")
if(WIN64_NATIVE_RG)
    add_test(NAME win64_ripgrep_pairs_check COMMAND "${Python3_EXECUTABLE}" -B
        "${bench_dir}/ripgrep.py" "$<TARGET_FILE:transmute-win64>" --native "${WIN64_NATIVE_RG}"
        --exe "${WIN64_RIPGREP}" --check)
    set_tests_properties(win64_ripgrep_pairs_check PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
endif()

set(WIN64_SQLITE "${PROJECT_SOURCE_DIR}/artifacts/win64/sqlite/sqlite3.exe" CACHE FILEPATH
    "Optional SQLite 3.55.0 Windows AMD64 shell from scripts/win64/fetch-sqlite.sh")
foreach(mode interp jit)
    add_test(NAME win64_m4_sqlite_${mode} COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/win64/sqlite_cli.py" "$<TARGET_FILE:transmute-win64>"
        "${WIN64_SQLITE}" --engine "${mode}")
    set_tests_properties(win64_m4_sqlite_${mode} PROPERTIES TIMEOUT 100 SKIP_RETURN_CODE 77)
endforeach()

set(WIN64_7ZIP "${PROJECT_SOURCE_DIR}/artifacts/win64/7zip/x64/7za.exe" CACHE FILEPATH
    "Optional official x64 7-Zip Extra 26.06 (scripts/win64/fetch-7zip.sh)")
if(EXISTS "${WIN64_7ZIP}")
    add_test(NAME win64_m4_real_cli COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/win64/real_cli.py"
        "$<TARGET_FILE:transmute-win64>" "${WIN64_7ZIP}" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_m4_real_cli PROPERTIES TIMEOUT 200)
endif()

set(runtime_tests "${PROJECT_SOURCE_DIR}/tests/win64/runtime")
win64_import_library(urls_wininet "${runtime_tests}")
win64_import_library(urls_winhttp "${runtime_tests}")
win64_fixture(urls SOURCE "${runtime_tests}/urls.c"
    LIBS "${kernel_lib}" "${guest_dir}/urls_wininet.lib" "${guest_dir}/urls_winhttp.lib"
    HEADERS "${api_header}")
add_test(NAME win64_m4_urls COMMAND "${Python3_EXECUTABLE}" -B "${runtime_tests}/urls.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/urls.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_urls PROPERTIES TIMEOUT 65)
foreach(crt msvcrt ucrtbase)
    win64_import_library(stream_paths_${crt} "${runtime_tests}")
    win64_fixture(stream_paths_${crt} SOURCE "${runtime_tests}/stream_paths.c"
        LIBS "${kernel_lib}" "${guest_dir}/stream_paths_${crt}.lib")
    add_test(NAME win64_m4_stream_paths_${crt} COMMAND "${Python3_EXECUTABLE}" -B
        "${runtime_tests}/stream_paths.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/stream_paths_${crt}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_m4_stream_paths_${crt} PROPERTIES TIMEOUT 65)
    set(scan_flags)
    if(crt STREQUAL "ucrtbase")
        set(scan_flags -DSCAN_UCRT=1)
    endif()
    win64_import_library(scan_input_${crt} "${runtime_tests}")
    win64_fixture(scan_input_${crt} SOURCE "${runtime_tests}/scan_input.c"
        LIBS "${kernel_lib}" "${guest_dir}/scan_input_${crt}.lib" FLAGS ${scan_flags})
    add_test(NAME win64_m4_scan_input_${crt} COMMAND "${Python3_EXECUTABLE}" -B
        "${runtime_tests}/scan_input.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/scan_input_${crt}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_m4_scan_input_${crt} PROPERTIES TIMEOUT 65)
endforeach()
win64_fixture(once SOURCE "${runtime_tests}/once.c" LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(init_once once)
win64_import_library(advapi32 "${runtime_tests}")
win64_fixture(registry SOURCE "${runtime_tests}/registry.c"
    LIBS "${kernel_lib}" "${guest_dir}/advapi32.lib" HEADERS "${api_header}"
    FLAGS -fno-vectorize -fno-slp-vectorize -fno-unroll-loops)
add_test(NAME win64_m4_registry COMMAND "${Python3_EXECUTABLE}"
    "${runtime_tests}/registry.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/registry.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m4_registry PROPERTIES TIMEOUT 60)

set(WIN64_NOTEPAD_DIR "${PROJECT_SOURCE_DIR}/artifacts/win64/notepad" CACHE PATH
    "Optional portable x64 Notepad++ from scripts/win64/fetch-notepad.sh")
foreach(engine interp jit)
    add_test(NAME "win64_m5_notepad_${engine}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/win64/probe-notepad.py"
            "$<TARGET_FILE:transmute-win64>" --engine "${engine}" --exercise
            --portable "${WIN64_NOTEPAD_DIR}")
    set_tests_properties("win64_m5_notepad_${engine}" PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
endforeach()

set(gui_tests "${PROJECT_SOURCE_DIR}/tests/win64/gui")
foreach(library user32 gdi32 comctl32 dwmapi uxtheme)
    win64_import_library(${library} "${gui_tests}")
endforeach()
win64_import_library(drawing "${gui_tests}")
win64_fixture(drawing SOURCE "${gui_tests}/drawing.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/gdi32.lib" "${guest_dir}/user32.lib" "${guest_dir}/drawing.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m5_drawing COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/drawing.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/drawing.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_drawing PROPERTIES TIMEOUT 65)
win64_import_library(display "${gui_tests}")
win64_fixture(display SOURCE "${gui_tests}/display.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/gdi32.lib" "${guest_dir}/user32.lib" "${guest_dir}/display.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m5_display COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/display.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/display.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_display PROPERTIES TIMEOUT 65)
foreach(program window edit desktop fonts family drag taskdlg tips hooks regions controls subclass events related text)
    win64_fixture(${program} SOURCE "${gui_tests}/${program}.c" SUBSYSTEM windows
        LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
            "${guest_dir}/comctl32.lib" "${guest_dir}/dwmapi.lib" "${guest_dir}/uxtheme.lib"
        HEADERS "${api_header}")
    win64_integration(m5_${program} ${program})
endforeach()

win64_import_library(buttons_user32 "${gui_tests}")
win64_fixture(buttons SOURCE "${gui_tests}/buttons.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/buttons_user32.lib"
    HEADERS "${api_header}")
win64_integration(m5_buttons buttons)
win64_import_library(faces_user32 "${gui_tests}")
win64_import_library(faces_gdi32 "${gui_tests}")
win64_fixture(faces SOURCE "${gui_tests}/faces.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/faces_user32.lib" "${guest_dir}/faces_gdi32.lib" HEADERS "${api_header}")
win64_integration(m5_faces faces)
win64_import_library(classes_user32 "${gui_tests}")
win64_fixture(classes SOURCE "${gui_tests}/classes.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/classes_user32.lib"
    HEADERS "${api_header}")
win64_integration(m5_classes classes)
win64_import_library(message_acp_user32 "${gui_tests}")
win64_fixture(message_acp SOURCE "${gui_tests}/message_acp.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/classes_user32.lib"
         "${guest_dir}/message_acp_user32.lib" HEADERS "${api_header}")
win64_integration(m5_message_acp message_acp)
win64_fixture(listbox SOURCE "${gui_tests}/listbox.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
         "${guest_dir}/message_acp_user32.lib" HEADERS "${api_header}")
win64_integration(m5_listbox listbox)
win64_fixture(tree SOURCE "${gui_tests}/tree.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" "${guest_dir}/comctl32.lib" HEADERS "${api_header}")
win64_integration(m5_tree tree)
win64_fixture(progress SOURCE "${gui_tests}/progress.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" "${guest_dir}/comctl32.lib" HEADERS "${api_header}")
win64_integration(m5_progress progress)
win64_import_library(dialog_acp_user32 "${gui_tests}")
add_custom_command(OUTPUT "${guest_dir}/dialog_acp.res"
    COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/dialog_acp.py"
        --make-resource "${guest_dir}/dialog_acp.res"
    DEPENDS "${gui_tests}/dialog_acp.py" VERBATIM)
win64_fixture(dialog_acp SOURCE "${gui_tests}/dialog_acp.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/message_acp_user32.lib" "${guest_dir}/dialog_acp_user32.lib"
         "${guest_dir}/dialog_acp.res" HEADERS "${api_header}")
win64_integration(m5_dialog_acp dialog_acp)
win64_import_library(window_owner_kernel32 "${gui_tests}")
win64_import_library(window_owner_user32 "${gui_tests}")
win64_fixture(window_owner SOURCE "${gui_tests}/window_owner.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/window_owner_kernel32.lib" "${guest_dir}/window_owner_user32.lib" HEADERS "${api_header}")
win64_integration(m5_window_owner window_owner)
# The USER32 threading model, in both engines.
win64_import_library(threads_user32 "${gui_tests}")
win64_import_library(threads_kernel32 "${gui_tests}")
win64_fixture(threads SOURCE "${gui_tests}/threads.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/surface_user32.lib"
         "${guest_dir}/window_owner_user32.lib" "${guest_dir}/threads_user32.lib"
         "${guest_dir}/threads_kernel32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_threads COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/threads.exe" "${CMAKE_CURRENT_BINARY_DIR}" "GUI threads OK")
set_tests_properties(win64_gui_threads PROPERTIES TIMEOUT 90)
# Handle reuse over a long run, and direct calls to built-in window procedures.
win64_import_library(handles_user32 "${gui_tests}")
win64_import_library(handles_gdi32 "${gui_tests}")
win64_fixture(handles SOURCE "${gui_tests}/handles.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/handles_user32.lib" "${guest_dir}/handles_gdi32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_handles COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/handles.exe" "${CMAKE_CURRENT_BINARY_DIR}" "GUI handles OK")
set_tests_properties(win64_gui_handles PROPERTIES TIMEOUT 90)
win64_import_library(tray_shell32 "${gui_tests}")
win64_import_library(tray_user32 "${gui_tests}")
win64_fixture(tray SOURCE "${gui_tests}/tray.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/tray_user32.lib"
        "${guest_dir}/tray_shell32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_tray COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/tray.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/tray.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_gui_tray PROPERTIES TIMEOUT 90)
win64_import_library(superclass_user32 "${gui_tests}")
win64_fixture(superclass SOURCE "${gui_tests}/superclass.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/superclass_user32.lib" "${guest_dir}/comctl32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_superclass COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/superclass.exe" "${CMAKE_CURRENT_BINARY_DIR}" "superclass OK")
set_tests_properties(win64_gui_superclass PROPERTIES TIMEOUT 90)
win64_import_library(nonclient_user32 "${gui_tests}")
win64_fixture(nonclient SOURCE "${gui_tests}/nonclient.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/nonclient_user32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_nonclient COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/nonclient.exe" "${CMAKE_CURRENT_BINARY_DIR}" "non-client area OK")
set_tests_properties(win64_gui_nonclient PROPERTIES TIMEOUT 90)
win64_import_library(activation_user32 "${gui_tests}")
win64_fixture(activation SOURCE "${gui_tests}/activation.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/activation_user32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_activation COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/activation.exe" "${CMAKE_CURRENT_BINARY_DIR}" "activation OK")
win64_fixture(timer_faults SOURCE "${gui_tests}/timer_faults.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${crt_lib}" "${guest_dir}/activation_user32.lib" HEADERS "${api_header}"
    FLAGS -fms-extensions -funwind-tables -fexceptions -fasync-exceptions)
add_test(NAME win64_gui_timer_faults COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/timer_faults.exe" "${CMAKE_CURRENT_BINARY_DIR}" "timer faults OK")
set_tests_properties(win64_gui_activation win64_gui_timer_faults PROPERTIES TIMEOUT 90)
win64_import_library(common_classes_user32 "${gui_tests}")
win64_fixture(common_classes SOURCE "${gui_tests}/common_classes.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/common_classes_user32.lib" "${guest_dir}/comctl32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_common_classes COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/common_classes.exe" "${CMAKE_CURRENT_BINARY_DIR}" "common classes OK")
set_tests_properties(win64_gui_common_classes PROPERTIES TIMEOUT 90)
# A dialog box as the main window, with a property sheet and a toolbar.
win64_import_library(sheet_user32 "${gui_tests}")
win64_import_library(sheet_comctl32 "${gui_tests}")
win64_fixture(sheet SOURCE "${gui_tests}/sheet.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/sheet_user32.lib" "${guest_dir}/sheet_comctl32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_sheet COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/sheet.exe" "${CMAKE_CURRENT_BINARY_DIR}" "dialog programs OK" "main close")
set_tests_properties(win64_gui_sheet PROPERTIES TIMEOUT 90)
win64_import_library(dropdown_user32 "${gui_tests}")
win64_fixture(dropdown SOURCE "${gui_tests}/dropdown.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/dropdown_user32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_dropdown COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/dropdown.exe" "${CMAKE_CURRENT_BINARY_DIR}" "drop-down lists OK")
set_tests_properties(win64_gui_dropdown PROPERTIES TIMEOUT 90)
win64_fixture(listview SOURCE "${gui_tests}/listview.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" "${guest_dir}/comctl32.lib"
    HEADERS "${api_header}")
win64_integration(m5_listview listview)
win64_fixture(listedit SOURCE "${gui_tests}/listedit.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/comctl32.lib"
    HEADERS "${api_header}")
win64_integration(m5_listedit listedit)
win64_fixture(listkeys SOURCE "${gui_tests}/listkeys.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/comctl32.lib" HEADERS "${api_header}")
add_test(NAME win64_m5_listkeys COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/listkeys.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/listkeys.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_listkeys PROPERTIES TIMEOUT 50)

win64_fixture(combo SOURCE "${gui_tests}/combo.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" "${guest_dir}/comctl32.lib"
    HEADERS "${api_header}")
win64_integration(m5_combo combo)
win64_import_library(accelerators_user32 "${gui_tests}")
add_custom_command(OUTPUT "${guest_dir}/accelerators.res"
    COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/accelerators.py"
        --make-resource "${guest_dir}/accelerators.res"
    DEPENDS "${gui_tests}/accelerators.py" VERBATIM)
win64_fixture(accelerators SOURCE "${gui_tests}/accelerators.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/accelerators_user32.lib"
        "${guest_dir}/accelerators.res" HEADERS "${api_header}")
win64_integration(m5_accelerators accelerators)

win64_fixture(scripted SOURCE "${gui_tests}/scripted.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" HEADERS "${api_header}")
add_test(NAME win64_m5_scripted
    COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/scripted.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/scripted.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_scripted PROPERTIES TIMEOUT 60)

win64_fixture(viewer SOURCE "${gui_tests}/viewer.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" HEADERS "${api_header}")
add_test(NAME win64_m5_viewer
    COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/viewer.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/viewer.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_viewer PROPERTIES TIMEOUT 20)

win64_fixture(messagebox SOURCE "${gui_tests}/messagebox.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" HEADERS "${api_header}")
add_test(NAME win64_m5_messagebox
    COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/messagebox.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/messagebox.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_messagebox PROPERTIES TIMEOUT 90)

win64_import_library(comdlg32 "${gui_tests}")
win64_fixture(file_dialog SOURCE "${gui_tests}/file_dialog.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/comdlg32.lib" HEADERS "${api_header}")
add_test(NAME win64_m5_file_dialog
    COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/file_dialog.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/file_dialog.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_file_dialog PROPERTIES TIMEOUT 90)

set(com_tests "${PROJECT_SOURCE_DIR}/tests/win64/com")
foreach(lib activation activation_kernel activation_registry)
    win64_import_library(${lib} "${com_tests}")
endforeach()
win64_fixture(server DLL SOURCE "${com_tests}/server.c" ENTRY dll_entry
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h")
win64_fixture(client SOURCE "${com_tests}/client.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/activation_registry.lib"
    HEADERS "${com_tests}/activation.h")
add_test(NAME win64_m6_com_activation
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/com.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/client.exe" "${guest_dir}/server.dll" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_activation PROPERTIES TIMEOUT 75)

win64_import_library(registration "${com_tests}")
win64_fixture(com_registration SOURCE "${com_tests}/registration.c"
    LIBS "${guest_dir}/registration.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h")
add_test(NAME win64_m6_com_registration
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/registration.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_registration.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_registration PROPERTIES TIMEOUT 60)

win64_import_library(malloc "${com_tests}")
win64_fixture(com_allocator SOURCE "${com_tests}/allocator.c"
    LIBS "${guest_dir}/malloc.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h")
add_test(NAME win64_m6_com_allocator
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/allocator.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_allocator.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_allocator PROPERTIES TIMEOUT 60)

win64_import_library(stream "${com_tests}")
win64_fixture(com_stream SOURCE "${com_tests}/stream.c"
    LIBS "${guest_dir}/stream.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h")
add_test(NAME win64_m6_com_stream
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/stream.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_stream.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_stream PROPERTIES TIMEOUT 60)

win64_import_library(persist "${com_tests}")
win64_fixture(com_persist SOURCE "${com_tests}/persist.c"
    LIBS "${guest_dir}/persist.lib" "${guest_dir}/stream.lib" "${guest_dir}/registration.lib"
        "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h")
add_test(NAME win64_m6_com_persist
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/persist.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_persist.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_persist PROPERTIES TIMEOUT 60)

win64_import_library(safearray "${com_tests}")
win64_fixture(com_safearray SOURCE "${com_tests}/safearray.c"
    LIBS "${guest_dir}/safearray.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h")
add_test(NAME win64_m6_com_safearray
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/safearray.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_safearray.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_safearray PROPERTIES TIMEOUT 60)

win64_import_library(typelib "${com_tests}")
win64_fixture(com_typelib SOURCE "${com_tests}/typelib.c"
    LIBS "${guest_dir}/typelib.lib" "${guest_dir}/safearray.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h")
add_test(NAME win64_m6_com_typelib
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/typelib.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_typelib.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_typelib PROPERTIES TIMEOUT 60)

win64_import_library(docfile "${com_tests}")
win64_fixture(com_storage SOURCE "${com_tests}/storage.c"
    LIBS "${guest_dir}/docfile.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h")
add_test(NAME win64_m6_com_storage
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/storage.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_storage.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_storage PROPERTIES TIMEOUT 60)

win64_fixture(com_variant SOURCE "${com_tests}/variant.c"
    LIBS "${guest_dir}/safearray.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/activation.lib" "${guest_dir}/registration.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h")
add_test(NAME win64_m6_com_variant
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/variant.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_variant.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_variant PROPERTIES TIMEOUT 60)

win64_import_library(dispatch "${com_tests}")
win64_fixture(com_dispatch SOURCE "${com_tests}/dispatch.c"
    LIBS "${guest_dir}/dispatch.lib" "${guest_dir}/safearray.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h" "${com_tests}/dispatch.h")
add_test(NAME win64_m6_com_dispatch
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/dispatch.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_dispatch.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_dispatch PROPERTIES TIMEOUT 60)

win64_import_library(std_dispatch "${com_tests}")
win64_fixture(com_std_dispatch SOURCE "${com_tests}/std_dispatch.c"
    LIBS "${guest_dir}/std_dispatch.lib" "${guest_dir}/dispatch.lib" "${guest_dir}/safearray.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h" "${com_tests}/dispatch.h" "${com_tests}/std_dispatch.h")
add_test(NAME win64_m6_com_std_dispatch
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/std_dispatch.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_std_dispatch.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_std_dispatch PROPERTIES TIMEOUT 60)

win64_fixture(com_dispatch_fp SOURCE "${com_tests}/dispatch_fp.c"
    LIBS "${guest_dir}/std_dispatch.lib" "${guest_dir}/safearray.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h" "${com_tests}/dispatch.h" "${com_tests}/std_dispatch.h")
add_test(NAME win64_m6_com_dispatch_fp
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/dispatch_fp.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_dispatch_fp.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_dispatch_fp PROPERTIES TIMEOUT 60)

win64_fixture(com_wic SOURCE "${com_tests}/wic.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h" "${com_tests}/wic.h" "${com_tests}/wic_sample.h")
add_test(NAME win64_m6_com_wic
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/wic.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_wic.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_wic PROPERTIES TIMEOUT 65)

win64_fixture(com_wic_stream SOURCE "${com_tests}/wic_stream.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h" "${com_tests}/wic.h" "${com_tests}/wic_sample.h")
add_test(NAME win64_m6_com_wic_stream
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/wic_stream.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_wic_stream.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_wic_stream PROPERTIES TIMEOUT 65)

win64_fixture(com_wic_encode SOURCE "${com_tests}/wic_encode.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h" "${com_tests}/wic.h" "${com_tests}/wic_sample.h")
add_test(NAME win64_m6_com_wic_encode
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/wic_encode.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_wic_encode.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_wic_encode PROPERTIES TIMEOUT 65)

win64_import_library(shell_item "${com_tests}")
win64_fixture(com_shell_item SOURCE "${com_tests}/shell_item.c"
    LIBS "${guest_dir}/shell_item.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
        "${guest_dir}/malloc.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/shell_item.h")
add_test(NAME win64_m6_com_shell_item
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/shell_item.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_shell_item.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_shell_item PROPERTIES TIMEOUT 65)

win64_import_library(shell_folder "${com_tests}")
win64_fixture(com_shell_folder SOURCE "${com_tests}/shell_folder.c"
    LIBS "${guest_dir}/shell_folder.lib" "${guest_dir}/shell_item.lib" "${guest_dir}/activation.lib"
        "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/shell_item.h")
add_test(NAME win64_m6_com_shell_folder
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/shell_folder.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_shell_folder.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_shell_folder PROPERTIES TIMEOUT 65)

win64_fixture(com_shell_dialog SOURCE "${com_tests}/shell_dialog.c"
    LIBS "${guest_dir}/shell_item.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
        "${guest_dir}/malloc.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/shell_item.h")
add_test(NAME win64_m6_com_shell_dialog
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/shell_dialog.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_shell_dialog.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_shell_dialog PROPERTIES TIMEOUT 90)

win64_import_library(shell_browse "${com_tests}")
win64_fixture(com_shell_browse SOURCE "${com_tests}/shell_browse.c"
    LIBS "${guest_dir}/shell_browse.lib" "${guest_dir}/user32.lib" "${guest_dir}/shell_item.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
        "${guest_dir}/malloc.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/shell_item.h")
add_test(NAME win64_m6_com_shell_browse
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/shell_browse.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_shell_browse.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_shell_browse PROPERTIES TIMEOUT 90)

win64_import_library(ole_clipboard "${com_tests}")
win64_import_library(ole_format "${com_tests}")
win64_fixture(com_ole_clipboard SOURCE "${com_tests}/ole_clipboard.c"
    LIBS "${guest_dir}/ole_clipboard.lib" "${guest_dir}/ole_format.lib" "${guest_dir}/activation.lib"
        "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib" "${guest_dir}/clipboard.lib" "${guest_dir}/user32.lib"
    HEADERS "${com_tests}/ole_clipboard.h" "${com_tests}/activation.h" "${com_tests}/stream.h")
add_test(NAME win64_m6_com_ole_clipboard
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/ole_clipboard.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_ole_clipboard.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_ole_clipboard PROPERTIES TIMEOUT 90)

win64_import_library(ole_drag "${com_tests}")
win64_import_library(shell_drag "${com_tests}")
win64_import_library(drag_user "${com_tests}")
win64_fixture(com_ole_drag SOURCE "${com_tests}/ole_drag.c"
    LIBS "${guest_dir}/ole_drag.lib" "${guest_dir}/shell_drag.lib" "${guest_dir}/drag_user.lib"
        "${guest_dir}/ole_clipboard.lib"
        "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib" "${guest_dir}/clipboard.lib" "${guest_dir}/user32.lib"
    HEADERS "${com_tests}/ole_clipboard.h" "${com_tests}/activation.h" "${com_tests}/stream.h")
add_test(NAME win64_m6_com_ole_drag
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/ole_drag.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_ole_drag.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_ole_drag PROPERTIES TIMEOUT 90)

win64_import_library(error_info "${com_tests}")
win64_fixture(com_error_info SOURCE "${com_tests}/error_info.c"
    LIBS "${guest_dir}/error_info.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/dispatch.lib"
        "${guest_dir}/std_dispatch.lib" "${guest_dir}/safearray.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/safearray.h"
        "${com_tests}/dispatch.h" "${com_tests}/std_dispatch.h")
add_test(NAME win64_m6_com_error_info
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/error_info.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_error_info.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_error_info PROPERTIES TIMEOUT 90)

win64_import_library(shell_stream "${com_tests}")
win64_fixture(com_shell_stream SOURCE "${com_tests}/shell_stream.c"
    LIBS "${guest_dir}/shell_stream.lib" "${guest_dir}/activation.lib"
        "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib"
    HEADERS "${com_tests}/stream.h" "${com_tests}/activation.h")
add_test(NAME win64_m6_com_shell_stream
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/shell_stream.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_shell_stream.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_shell_stream PROPERTIES TIMEOUT 90)

win64_fixture(com_wic_file SOURCE "${com_tests}/wic_file.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib" "${guest_dir}/shell_stream.lib"
    HEADERS "${com_tests}/wic.h" "${com_tests}/stream.h" "${com_tests}/activation.h")
add_test(NAME win64_m6_com_wic_file
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/wic_file.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_wic_file.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_wic_file PROPERTIES TIMEOUT 90)

win64_fixture(com_operations SOURCE "${com_tests}/operations.c"
    LIBS "${guest_dir}/shell_item.lib" "${guest_dir}/shell_stream.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/operations.h" "${com_tests}/shell_item.h" "${com_tests}/activation.h")
add_test(NAME win64_m6_com_operations
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/operations.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_operations.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_operations PROPERTIES TIMEOUT 90)

win64_fixture(com_operation_array SOURCE "${com_tests}/operation_array.c"
    LIBS "${guest_dir}/shell_item.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/operations.h" "${com_tests}/shell_item.h" "${com_tests}/activation.h")
add_test(NAME win64_m6_com_operation_array
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/operation_array.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_operation_array.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_operation_array PROPERTIES TIMEOUT 90)

win64_fixture(com_global_table SOURCE "${com_tests}/global_table.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/activation.h")
add_test(NAME win64_m6_com_global_table
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/global_table.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_global_table.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_global_table PROPERTIES TIMEOUT 90)

win64_fixture(com_marshal SOURCE "${com_tests}/marshal.c"
    LIBS "${guest_dir}/stream.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/stream.h" "${com_tests}/activation.h")
add_test(NAME win64_m6_com_marshal
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/marshal.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_marshal.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_marshal PROPERTIES TIMEOUT 90)

win64_fixture(com_free_threaded SOURCE "${com_tests}/free_threaded.c"
    LIBS "${guest_dir}/stream.lib" "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib"
    HEADERS "${com_tests}/stream.h" "${com_tests}/activation.h")
add_test(NAME win64_m6_com_free_threaded
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/free_threaded.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_free_threaded.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_free_threaded PROPERTIES TIMEOUT 90)

win64_fixture(com_wic_bmp SOURCE "${com_tests}/wic_bmp.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h" "${com_tests}/wic.h")
add_test(NAME win64_m6_com_wic_bmp
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/wic_bmp.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_wic_bmp.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_wic_bmp PROPERTIES TIMEOUT 90)

win64_fixture(com_wic_jpeg SOURCE "${com_tests}/wic_jpeg.c"
    LIBS "${guest_dir}/activation.lib" "${guest_dir}/activation_kernel.lib" "${guest_dir}/stream.lib"
    HEADERS "${com_tests}/activation.h" "${com_tests}/stream.h" "${com_tests}/wic.h")
add_test(NAME win64_m6_com_wic_jpeg
    COMMAND "${Python3_EXECUTABLE}" -B "${com_tests}/wic_jpeg.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/com_wic_jpeg.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_com_wic_jpeg PROPERTIES TIMEOUT 90)

win64_import_library(ole32 "${runtime_tests}")
win64_fixture(com SOURCE "${runtime_tests}/com.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/ole32.lib"
    HEADERS "${api_header}")
win64_integration(com com)

set(shell_paths_tests "${PROJECT_SOURCE_DIR}/tests/win64/shell_paths")
win64_import_library(shell_paths_shell32 "${shell_paths_tests}")
win64_import_library(shell_paths_shlwapi "${shell_paths_tests}")
win64_fixture(shell_paths SOURCE "${shell_paths_tests}/shell_paths.c" HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/ole32.lib" "${guest_dir}/shell_paths_shell32.lib"
        "${guest_dir}/shell_paths_shlwapi.lib"
    FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_shell_paths COMMAND "${Python3_EXECUTABLE}" -B "${shell_paths_tests}/verify.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/shell_paths.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_shell_paths PROPERTIES TIMEOUT 60)

win64_import_library(dwrite "${gui_tests}")
win64_fixture(dwrite SOURCE "${gui_tests}/dwrite.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/dwrite.lib" HEADERS "${api_header}")
win64_integration(m6_dwrite dwrite)
win64_import_library(d2d "${gui_tests}")
foreach(program d2d geometry)
    win64_fixture(${program} SOURCE "${gui_tests}/${program}.c" SUBSYSTEM windows
        LIBS "${kernel_lib}" "${guest_dir}/dwrite.lib" "${guest_dir}/d2d.lib"
            "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" HEADERS "${api_header}")
    win64_integration(m6_${program} ${program})
endforeach()
win64_fixture(canvas SOURCE "${gui_tests}/canvas.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/d2d.lib" "${guest_dir}/ole32.lib"
        "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" HEADERS "${api_header}")
win64_integration(m6_canvas canvas)
win64_fixture(owndc SOURCE "${gui_tests}/owndc.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" HEADERS "${api_header}")
win64_integration(m6_owndc owndc)
win64_import_library(usp10 "${gui_tests}")
win64_fixture(uniscribe SOURCE "${gui_tests}/uniscribe.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/usp10.lib" "${guest_dir}/gdi32.lib" HEADERS "${api_header}")
win64_integration(m6_uniscribe uniscribe)

win64_import_library(imm32 "${gui_tests}")
win64_fixture(ime SOURCE "${gui_tests}/ime.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/imm32.lib"
    HEADERS "${api_header}")
win64_integration(m5_ime ime)

win64_import_library(clipboard "${gui_tests}")
win64_fixture(clipboard SOURCE "${gui_tests}/clipboard.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/clipboard.lib"
    HEADERS "${api_header}")
win64_integration(m5_clipboard clipboard)

function(win64_resource_fixture name)
    set(script "${runtime_tests}/${name}.py")
    set(resource "${guest_dir}/${name}.res")
    add_custom_command(OUTPUT "${resource}"
        COMMAND "${Python3_EXECUTABLE}" "${script}" --make-resource "${resource}"
        DEPENDS "${script}" VERBATIM)
    win64_import_library(${name} "${runtime_tests}")
    win64_fixture(${name} SOURCE "${runtime_tests}/${name}.c"
        LIBS "${kernel_lib}" "${guest_dir}/${name}.lib" "${resource}" ${ARGN}
        HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
    if(name STREQUAL "resources")
        set(resource_linker "${WIN64_lld_link}")
    endif()
    add_test(NAME win64_${name} COMMAND "${Python3_EXECUTABLE}" "${script}"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/${name}.exe" "${CMAKE_CURRENT_BINARY_DIR}"
        "${WIN64_llvm_readobj}" ${resource_linker})
    set_tests_properties(win64_${name} PROPERTIES TIMEOUT 45)
endfunction()
win64_resource_fixture(version)
win64_import_library(resources_user32 "${runtime_tests}")
win64_resource_fixture(resources "${guest_dir}/resources_user32.lib")

set(installer "${PROJECT_SOURCE_DIR}/tests/win64/install")
add_custom_command(OUTPUT "${guest_dir}/payload.res"
    COMMAND "${Python3_EXECUTABLE}" "${installer}/package.py"
        "${guest_dir}/edit.exe" "${guest_dir}/payload.res"
    DEPENDS "${installer}/package.py" "${guest_dir}/edit.exe" VERBATIM)
win64_fixture(setup SOURCE "${installer}/setup.c" HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/resources.lib" "${guest_dir}/advapi32.lib" "${guest_dir}/payload.res"
    FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
# A genuine PE32 bootstrapper makes WoW64 detection independent of the loader.
add_custom_command(OUTPUT "${guest_dir}/bootstrap32.exe" BYPRODUCTS "${guest_dir}/bootstrap32.obj"
    COMMAND "${WIN64_clang}" --target=i686-pc-windows-msvc -O2 -ffreestanding -nostdinc
        -c "${installer}/bootstrap32.c" -o "${guest_dir}/bootstrap32.obj"
    COMMAND "${WIN64_lld_link}" /nologo /machine:x86 /nodefaultlib /timestamp:0 /entry:entry
        /subsystem:windows "/out:${guest_dir}/bootstrap32.exe" "${guest_dir}/bootstrap32.obj"
    DEPENDS "${installer}/bootstrap32.c" VERBATIM)
add_custom_target(win64_fixture_bootstrap32 ALL DEPENDS "${guest_dir}/bootstrap32.exe")
add_test(NAME win64_m6_install_cycle COMMAND "${Python3_EXECUTABLE}" "${installer}/cycle.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/setup.exe" "${guest_dir}/edit.exe"
    "${guest_dir}/bootstrap32.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_install_cycle PROPERTIES TIMEOUT 90)

set(WIN64_7ZIP_SETUP "${PROJECT_SOURCE_DIR}/artifacts/win64/7zip/7z2606-x64.exe" CACHE FILEPATH
    "Optional official x64 7-Zip setup from scripts/win64/fetch-7zip-setup.sh")
win64_fixture(zip_registration SOURCE "${installer}/zip_registration.c" HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/advapi32.lib")
foreach(mode interp jit)
    add_test(NAME win64_m5_7zip_file_manager_${mode} COMMAND "${Python3_EXECUTABLE}" -B
        "${gui_tests}/file_manager.py" "$<TARGET_FILE:transmute-win64>" "${WIN64_7ZIP_SETUP}"
        --engine "${mode}")
    set_tests_properties(win64_m5_7zip_file_manager_${mode} PROPERTIES TIMEOUT 100 SKIP_RETURN_CODE 77)
    add_test(NAME win64_m6_7zip_setup_${mode} COMMAND "${Python3_EXECUTABLE}" "${installer}/zip_setup.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/zip_registration.exe" "${WIN64_7ZIP_SETUP}"
        --engine "${mode}")
    set_tests_properties(win64_m6_7zip_setup_${mode} PROPERTIES TIMEOUT 260 SKIP_RETURN_CODE 77)
endforeach()

set(compat_tests "${PROJECT_SOURCE_DIR}/tests/win64/compat")
win64_import_library(compat_kernel32 "${compat_tests}")
win64_import_library(compat_advapi32 "${compat_tests}")
win64_fixture(compat_kernel SOURCE "${compat_tests}/compat_kernel.c"
    LIBS "${guest_dir}/compat_kernel32.lib" "${guest_dir}/compat_advapi32.lib" HEADERS "${api_header}")
win64_integration(compat_kernel compat_kernel)
win64_import_library(compat_fiber_kernel32 "${compat_tests}")
win64_fixture(compat_fiber SOURCE "${compat_tests}/compat_fiber.c"
    LIBS "${guest_dir}/compat_fiber_kernel32.lib" HEADERS "${api_header}")
win64_integration(compat_fiber compat_fiber)
win64_import_library(compat_security_kernel32 "${compat_tests}")
win64_import_library(compat_security_advapi32 "${compat_tests}")
win64_fixture(compat_security SOURCE "${compat_tests}/compat_security.c"
    LIBS "${guest_dir}/compat_security_kernel32.lib" "${guest_dir}/compat_security_advapi32.lib" HEADERS "${api_header}")
win64_integration(compat_security compat_security)
foreach(module kernel32 crypt32 secur32 ws2_32 user32)
    win64_import_library(compat_crypto_${module} "${compat_tests}")
    list(APPEND compat_crypto_libs "${guest_dir}/compat_crypto_${module}.lib")
endforeach()
win64_fixture(compat_crypto SOURCE "${compat_tests}/compat_crypto.c" LIBS ${compat_crypto_libs} HEADERS "${api_header}")
win64_integration(compat_crypto compat_crypto)
win64_import_library(compat_extra_kernel32 "${compat_tests}")
win64_fixture(compat_extra SOURCE "${compat_tests}/compat_extra.c"
    LIBS "${guest_dir}/compat_extra_kernel32.lib" HEADERS "${api_header}")
win64_integration(compat_extra compat_extra)
foreach(module kernel32 kernelbase combase ntdll user32 rpcrt4 dwmapi shlwapi shell32)
    win64_import_library(compat_core_${module} "${compat_tests}")
    list(APPEND compat_core_libs "${guest_dir}/compat_core_${module}.lib")
endforeach()
win64_fixture(compat_core SOURCE "${compat_tests}/compat_core.c" LIBS ${compat_core_libs} HEADERS "${api_header}")
win64_integration(compat_core compat_core)
win64_fixture(compat_apps SOURCE "${compat_tests}/compat_apps.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
win64_integration(compat_apps compat_apps)
foreach(module kernel32 gdi32 user32 setupapi advapi32)
    win64_import_library(compat_display_${module} "${compat_tests}")
    list(APPEND compat_display_libs "${guest_dir}/compat_display_${module}.lib")
endforeach()
win64_fixture(compat_display SOURCE "${compat_tests}/compat_display.c"
    LIBS ${compat_display_libs} HEADERS "${api_header}")
win64_integration(compat_display compat_display)
win64_fixture(compat_process SOURCE "${compat_tests}/compat_process.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}")
add_test(NAME win64_compat_process COMMAND "${Python3_EXECUTABLE}"
    "${compat_tests}/run_in_prefix.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/compat_process.exe" process.exe "jobs, completion messages, debug events and process control OK")
set_tests_properties(win64_compat_process PROPERTIES TIMEOUT 120)
win64_import_library(compat_shell32 "${compat_tests}")
win64_import_library(compat_shell_kernel32 "${compat_tests}")
win64_fixture(compat_shell SOURCE "${compat_tests}/compat_shell.c"
    LIBS "${guest_dir}/compat_shell_kernel32.lib" "${guest_dir}/compat_shell32.lib" HEADERS "${api_header}")
add_test(NAME win64_compat_shell COMMAND "${Python3_EXECUTABLE}"
    "${compat_tests}/run_in_prefix.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/compat_shell.exe" shell.exe "shell execution and file operations OK")
set_tests_properties(win64_compat_shell PROPERTIES TIMEOUT 90)

win64_fixture(environment SOURCE "${runtime_tests}/environment.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}"
    FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_environment_children COMMAND "${Python3_EXECUTABLE}"
    "${runtime_tests}/environment.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/environment.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_environment_children PROPERTIES TIMEOUT 65)

win64_import_library(shell32 "${runtime_tests}")
win64_import_library(shlwapi "${runtime_tests}")
win64_fixture(shell SOURCE "${runtime_tests}/shell.c"
    LIBS "${kernel_lib}" "${guest_dir}/shlwapi.lib" "${guest_dir}/shell32.lib" "${guest_dir}/ole32.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
win64_integration(shell shell)
win64_import_library(icons_shell32 "${gui_tests}")
win64_fixture(shell_icons SOURCE "${gui_tests}/shell_icons.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" "${guest_dir}/comctl32.lib"
         "${guest_dir}/shell32.lib" "${guest_dir}/ole32.lib" "${guest_dir}/icons_shell32.lib"
    HEADERS "${api_header}")
add_test(NAME win64_m5_shell_icons COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/shell_icons.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/shell_icons.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m5_shell_icons PROPERTIES TIMEOUT 65)
win64_fixture(associations HEADERS "${api_header}" LIBS "${kernel_lib}" "${guest_dir}/advapi32.lib")
win64_integration(associations associations)

set(graphics_tests "${PROJECT_SOURCE_DIR}/tests/win64/graphics")
win64_import_library(d3d11 "${graphics_tests}")
win64_import_library(dxgi "${graphics_tests}")
win64_import_library(gl_opengl32 "${graphics_tests}")
win64_import_library(gl_gdi32 "${graphics_tests}")
win64_fixture(gl SOURCE "${graphics_tests}/gl.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gl_opengl32.lib" "${guest_dir}/gl_gdi32.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_gl COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/gl.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gl.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_gl PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
win64_import_library(gl_core "${graphics_tests}")
win64_fixture(gl_core SOURCE "${graphics_tests}/gl_core.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gl_core.lib" "${guest_dir}/gl_gdi32.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_gl_core COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/gl_core.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gl_core.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_gl_core PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
win64_fixture(devices SOURCE "${graphics_tests}/devices.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_devices COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/devices.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/devices.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_devices PROPERTIES TIMEOUT 65)
win64_import_library(gl_arrays "${graphics_tests}")
win64_fixture(gl_arrays SOURCE "${graphics_tests}/gl_arrays.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gl_opengl32.lib" "${guest_dir}/gl_gdi32.lib" "${guest_dir}/gl_arrays.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_gl_arrays COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/gl_arrays.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gl_arrays.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_gl_arrays PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
win64_import_library(gl_texture "${graphics_tests}")
win64_fixture(gl_texture SOURCE "${graphics_tests}/gl_texture.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gl_opengl32.lib" "${guest_dir}/gl_gdi32.lib" "${guest_dir}/gl_arrays.lib" "${guest_dir}/gl_texture.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_gl_texture COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/gl_texture.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gl_texture.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_gl_texture PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
win64_import_library(gl_lighting "${graphics_tests}")
win64_fixture(gl_lighting SOURCE "${graphics_tests}/gl_lighting.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gl_opengl32.lib" "${guest_dir}/gl_gdi32.lib" "${guest_dir}/gl_arrays.lib" "${guest_dir}/gl_lighting.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_gl_lighting COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/gl_lighting.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gl_lighting.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_m6_gl_lighting PROPERTIES TIMEOUT 65 SKIP_RETURN_CODE 77)
foreach(program d3d11 triangle swapchain texture composite dynamic depth instanced mipmaps lighting indirect queries dxgi flip formats postprocess compute_gpu storage flow blocks cubes mrt vertex_fetch slots indexed_constants workgroups atomic_gpu aliases depth_sample sample_defaults pcf depth_copy typed_gpu texture_atomic)
    set(graphics_imports "")
    if(program MATCHES "^(dxgi|flip|formats|postprocess|compute_gpu|storage|flow|slots|indexed_constants|workgroups|atomic_gpu|aliases|depth_sample|sample_defaults|pcf|depth_copy|typed_gpu|texture_atomic)$")
        list(APPEND graphics_imports "${guest_dir}/dxgi.lib")
    endif()
    set(graphics_headers "${api_header}")
    if(program MATCHES "^(compute_gpu|storage|flow|slots|indexed_constants|workgroups|atomic_gpu|typed_gpu|texture_atomic)$")
        list(APPEND graphics_headers "${graphics_tests}/compute.h")
    endif()
    if(program MATCHES "^(texture|composite|dynamic|depth|instanced|mipmaps|lighting|indirect|queries|dxgi|flip|formats|postprocess|compute_gpu|storage|flow|blocks|cubes|mrt|vertex_fetch|slots|indexed_constants|workgroups|atomic_gpu|aliases|depth_sample|sample_defaults|pcf|depth_copy|typed_gpu|texture_atomic)$")
        list(APPEND graphics_headers "${graphics_tests}/quad.h")
    endif()
    win64_fixture(${program} SOURCE "${graphics_tests}/${program}.c"
        LIBS "${kernel_lib}" ${graphics_imports} "${guest_dir}/d3d11.lib" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
        HEADERS ${graphics_headers}
        FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
    add_test(NAME win64_m6_${program} COMMAND "${Python3_EXECUTABLE}"
        "${graphics_tests}/${program}.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/${program}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_m6_${program} PROPERTIES TIMEOUT 65)
endforeach()

# The built-in d3d9.dll renders through the same Metal queue as D3D11, and
# d3d8.dll through d3d9.dll's device core.
win64_import_library(d3d9 "${graphics_tests}")
win64_import_library(d3d8 "${graphics_tests}")
win64_import_library(ddraw "${graphics_tests}")
foreach(program d3d9 d3d9_pipeline d3d8 ddraw d3d7)
    win64_fixture(${program} SOURCE "${graphics_tests}/${program}.c"
        LIBS "${kernel_lib}" "${guest_dir}/d3d9.lib" "${guest_dir}/d3d8.lib" "${guest_dir}/ddraw.lib"
             "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
        HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
    add_test(NAME win64_m6_${program} COMMAND "${Python3_EXECUTABLE}" -B
        "${graphics_tests}/${program}.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/${program}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties(win64_m6_${program} PROPERTIES TIMEOUT 65)
endforeach()

# SDL 2's Direct3D 9 renderer from the fetched release DLL (fetch-sdl2.sh).
win64_fixture(sdl_d3d9 SOURCE "${graphics_tests}/sdl_d3d9.c"
    LIBS "${kernel_lib}" HEADERS "${api_header}" FLAGS -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
add_test(NAME win64_m6_sdl_d3d9 COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/sdl_d3d9.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/sdl_d3d9.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "${PROJECT_SOURCE_DIR}/artifacts/win64/sdl2/SDL2.dll")
set_tests_properties(win64_m6_sdl_d3d9 PROPERTIES TIMEOUT 130 SKIP_RETURN_CODE 77)

# `--d3d dxvk=DIR` loads Direct3D DLLs from DIR; an owned stand-in checks it.
win64_fixture(d3d_stand_in DLL NOENTRY SOURCE "${graphics_tests}/d3d_stand_in.c" HEADERS "${api_header}")
win64_fixture(d3d_route SOURCE "${graphics_tests}/d3d_route.c"
    LIBS "${kernel_lib}" "${guest_dir}/d3d11.lib" HEADERS "${api_header}")
add_test(NAME win64_d3d_route COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/d3d_route.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/d3d_route.exe" "${guest_dir}/d3d_stand_in.dll"
    "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_d3d_route PROPERTIES TIMEOUT 120)
# Reports what the opt-in Direct3D 9 and 12 runtimes do on this host.
win64_fixture(d3d_probe SOURCE "${graphics_tests}/d3d_probe.c"
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib" HEADERS "${api_header}")
add_test(NAME win64_d3d_probe COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/d3d_probe.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/d3d_probe.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "${TRANSMUTE_MOLTENVK}" "${PROJECT_SOURCE_DIR}/artifacts/win64/dxvk/1.10.3"
    "${PROJECT_SOURCE_DIR}/artifacts/win64/vkd3d-proton/3.2")
set_tests_properties(win64_d3d_probe PROPERTIES TIMEOUT 200)

# Vulkan guests run over vulkan-1.dll, which forwards to a fetched MoltenVK
# (scripts/win64/fetch-moltenvk.sh). Without the download the tests are skipped.
win64_import_library(vulkan-1 "${graphics_tests}")
add_custom_command(OUTPUT "${guest_dir}/vulkan_shaders.h"
    COMMAND "${Python3_EXECUTABLE}" -B "${graphics_tests}/spirv.py" "${guest_dir}/vulkan_shaders.h"
    DEPENDS "${graphics_tests}/spirv.py" VERBATIM)
foreach(program vulkan vulkan_swapchain)
    win64_fixture(${program} SOURCE "${graphics_tests}/${program}.c"
        LIBS "${kernel_lib}" "${guest_dir}/vulkan-1.lib" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
        HEADERS "${api_header}" "${graphics_tests}/vulkan.h" "${guest_dir}/vulkan_shaders.h"
        FLAGS "-I${guest_dir}" -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
    if(EXISTS "${TRANSMUTE_MOLTENVK}")
        add_test(NAME win64_m6_${program} COMMAND "${Python3_EXECUTABLE}"
            "${graphics_tests}/${program}.py" "$<TARGET_FILE:transmute-win64>"
            "${guest_dir}/${program}.exe" "${CMAKE_CURRENT_BINARY_DIR}")
        set_tests_properties(win64_m6_${program} PROPERTIES TIMEOUT 65)
    endif()
endforeach()

add_test(NAME win64_persistent_cache COMMAND "${Python3_EXECUTABLE}"
    "${PROJECT_SOURCE_DIR}/tests/win64/jit/persistent.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/compute.exe" "${guest_dir}/jit_smc.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_persistent_cache PROPERTIES TIMEOUT 90)

foreach(program menus bitmaps icons dialogs)
    add_custom_command(OUTPUT "${guest_dir}/${program}.res"
        COMMAND "${Python3_EXECUTABLE}" "${gui_tests}/${program}.py"
            --make-resource "${guest_dir}/${program}.res"
        DEPENDS "${gui_tests}/${program}.py" VERBATIM)
    win64_fixture(${program} SOURCE "${gui_tests}/${program}.c" SUBSYSTEM windows
        LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
            "${guest_dir}/comctl32.lib" "${guest_dir}/icons_shell32.lib" "${guest_dir}/${program}.res"
        HEADERS "${api_header}")
    win64_integration(m5_${program} ${program})
endforeach()

win64_import_library(rebar_comctl32 "${gui_tests}")
win64_fixture(rebar SOURCE "${gui_tests}/rebar.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
        "${guest_dir}/rebar_comctl32.lib" "${guest_dir}/bitmaps.res"
    HEADERS "${api_header}")
win64_integration(m5_rebar rebar)

win64_import_library(bcrypt "${runtime_tests}")
win64_fixture(bcrypt SOURCE "${runtime_tests}/bcrypt.c" LIBS "${kernel_lib}" "${guest_dir}/bcrypt.lib"
    HEADERS "${api_header}" FLAGS -fno-unroll-loops)
add_test(NAME win64_bcrypt COMMAND "${Python3_EXECUTABLE}"
    "${runtime_tests}/bcrypt.py" "$<TARGET_FILE:transmute-win64>"
    "${guest_dir}/bcrypt.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_bcrypt PROPERTIES TIMEOUT 40)

win64_fixture(computation SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/x64/computation.c"
    FLAGS -mavx2 -mfma -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
win64_integration(fma_computation computation)
win64_fixture(extended SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/x64/extended.c")
win64_integration(extended_computation extended)
win64_fixture(search SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/x64/search.c"
    FLAGS -mavx2 -fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
win64_integration(byte_search search)

include(cmake/Win64Corpus.cmake)

set(WIN64_NATIVE_APPS "" CACHE PATH
    "Optional matched ARM64 SQLite and Node executables from scripts/win64/fetch-benchmarks.sh")
if(WIN64_NATIVE_APPS)
    foreach(app IN ITEMS sqlite node)
        if(app STREQUAL "node")
            set(native_name node)
            set(guest_exe "${WIN64_NODE}")
        else()
            set(native_name sqlite3)
            set(guest_exe "${WIN64_SQLITE}")
        endif()
        add_test(NAME win64_${app}_pairs_check COMMAND "${Python3_EXECUTABLE}" -B
            "${bench_dir}/application.py" "$<TARGET_FILE:transmute-win64>" "${app}"
            --exe "${guest_exe}" --native "${WIN64_NATIVE_APPS}/${native_name}" --check --count 128)
        set_tests_properties(win64_${app}_pairs_check PROPERTIES RUN_SERIAL TRUE TIMEOUT 250)
    endforeach()
endif()

# Winsock, resolver, IP Helper and HTTP in both network modes. Host-mode
# phases use loopback servers on 127.0.0.1 and ::1 only.
set(network_tests "${PROJECT_SOURCE_DIR}/tests/win64/network")
foreach(lib network_ws2_32 network_kernel32 network_iphlpapi)
    win64_import_library(${lib} "${network_tests}")
endforeach()
win64_fixture(network SOURCE "${network_tests}/network.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/network_kernel32.lib" "${guest_dir}/network_ws2_32.lib" "${guest_dir}/network_iphlpapi.lib")
add_test(NAME win64_network_sockets COMMAND "${Python3_EXECUTABLE}" -B "${network_tests}/network.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/network.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_network_sockets PROPERTIES TIMEOUT 180)
foreach(lib http_wininet http_winhttp)
    win64_import_library(${lib} "${network_tests}")
endforeach()
win64_fixture(http SOURCE "${network_tests}/http.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/network_kernel32.lib" "${guest_dir}/http_wininet.lib" "${guest_dir}/http_winhttp.lib")
add_test(NAME win64_network_http COMMAND "${Python3_EXECUTABLE}" -B "${network_tests}/http_verify.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/http.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_network_http PROPERTIES TIMEOUT 240)
add_test(NAME win64_network_apps COMMAND "${Python3_EXECUTABLE}" -B "${network_tests}/apps.py"
    "$<TARGET_FILE:transmute-win64>" --node "${WIN64_NODE}")
set_tests_properties(win64_network_apps PROPERTIES TIMEOUT 600 SKIP_RETURN_CODE 77)

# Additional UCRT/MSVCRT services found by the import census.
set(crt_extra_tests "${PROJECT_SOURCE_DIR}/tests/win64/crt_extra")
foreach(lib ucrtbase msvcrt kernel32)
    win64_import_library(crt_extra_${lib} "${crt_extra_tests}")
endforeach()
win64_fixture(crt_extra SOURCE "${crt_extra_tests}/crt_extra.c" HEADERS "${api_header}"
    LIBS "${guest_dir}/crt_extra_kernel32.lib" "${guest_dir}/crt_extra_ucrtbase.lib" "${guest_dir}/crt_extra_msvcrt.lib")
add_test(NAME win64_crt_extra COMMAND "${Python3_EXECUTABLE}" -B "${crt_extra_tests}/crt_extra.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/crt_extra.exe" "${CMAKE_CURRENT_BINARY_DIR}" "CRT extras OK\\r\\n")
set_tests_properties(win64_crt_extra PROPERTIES TIMEOUT 240)

# C++ runtime support: RTTI casts, exception_ptr, uncaught counts, the SE
# translator, MSVCRT's exception class and the MSVCP140 throwers.
set(cxx_support_tests "${PROJECT_SOURCE_DIR}/tests/win64/cxx_support")
foreach(lib vcr crt msvcrt msvcp)
    win64_import_library(cxx_support_${lib} "${cxx_support_tests}")
endforeach()
win64_fixture(cxx_support SOURCE "${cxx_support_tests}/cxx_support.cpp" HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/cxx_support_vcr.lib" "${guest_dir}/cxx_support_crt.lib"
         "${guest_dir}/cxx_support_msvcrt.lib" "${guest_dir}/cxx_support_msvcp.lib"
    FLAGS -std=c++20 -funwind-tables -fexceptions -fcxx-exceptions)
add_test(NAME win64_cxx_support COMMAND "${Python3_EXECUTABLE}" -B "${crt_extra_tests}/crt_extra.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/cxx_support.exe" "${CMAKE_CURRENT_BINARY_DIR}" "C++ support OK\\n")
set_tests_properties(win64_cxx_support PROPERTIES TIMEOUT 120)
foreach(lib vcr msvcp)
    win64_import_library(fh4_${lib} "${cxx_support_tests}")
endforeach()
win64_fixture(cxx_fh4 SOURCE "${cxx_support_tests}/fh4.S" FLAGS -Qunused-arguments
    LIBS "${kernel_lib}" "${guest_dir}/fh4_vcr.lib" "${guest_dir}/fh4_msvcp.lib"
         "${guest_dir}/cxx_support_vcr.lib")
add_test(NAME win64_cxx_fh4 COMMAND "${Python3_EXECUTABLE}" -B "${crt_extra_tests}/crt_extra.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/cxx_fh4.exe" "${CMAKE_CURRENT_BINARY_DIR}" "FH4 OK\\n")
set_tests_properties(win64_cxx_fh4 PROPERTIES TIMEOUT 120)
set(msvcp_streams_tests "${PROJECT_SOURCE_DIR}/tests/win64/msvcp_streams")
foreach(lib vcr crt msvcp)
    win64_import_library(msvcp_streams_${lib} "${msvcp_streams_tests}")
endforeach()
win64_fixture(msvcp_streams SOURCE "${msvcp_streams_tests}/msvcp_streams.cpp" HEADERS "${api_header}"
    LIBS "${kernel_lib}" "${guest_dir}/msvcp_streams_vcr.lib" "${guest_dir}/msvcp_streams_crt.lib" "${guest_dir}/msvcp_streams_msvcp.lib"
    FLAGS -std=c++20 -funwind-tables -fexceptions -fcxx-exceptions)
add_test(NAME win64_msvcp_streams COMMAND "${Python3_EXECUTABLE}" -B "${crt_extra_tests}/crt_extra.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/msvcp_streams.exe" "${CMAKE_CURRENT_BINARY_DIR}" "msvcp 140 OK\\r\\n")
set_tests_properties(win64_msvcp_streams PROPERTIES TIMEOUT 120)

# Broad Win32 GUI surface: owned behavioural fixtures, each run in both
# engines by surface.py with an optional offscreen event script.
foreach(library surface_user32 surface_gdi32 gdiplus winspool printing_comdlg32 misc_user32 text_gdi32 text_user32 commdlg_comdlg32 mdi_user32
        imaging_gdi32 imaging_msimg32 imaging_user32 imaging_comctl32 curves_gdi32
        uxframe_user32 uxframe_uxtheme uxframe_dwmapi uxframe_oleacc uxframe_imm32 dde_user32
        metafile_gdi32 uxframe_comctl32 richedit_user32 gdipaths_gdi32 dwinterop_gdi32 gdicore_gdi32 gditext_gdi32)
    win64_import_library(${library} "${gui_tests}")
endforeach()
set(surface_libs "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gdi32.lib"
    "${guest_dir}/surface_user32.lib" "${guest_dir}/surface_gdi32.lib" "${guest_dir}/gdiplus.lib"
    "${guest_dir}/winspool.lib" "${guest_dir}/printing_comdlg32.lib" "${guest_dir}/misc_user32.lib"
    "${guest_dir}/text_gdi32.lib" "${guest_dir}/text_user32.lib"
    "${guest_dir}/commdlg_comdlg32.lib" "${guest_dir}/mdi_user32.lib"
    "${guest_dir}/imaging_gdi32.lib" "${guest_dir}/imaging_msimg32.lib" "${guest_dir}/imaging_user32.lib"
    "${guest_dir}/imaging_comctl32.lib" "${guest_dir}/curves_gdi32.lib" "${guest_dir}/uxframe_user32.lib"
    "${guest_dir}/uxframe_uxtheme.lib" "${guest_dir}/uxframe_dwmapi.lib" "${guest_dir}/uxframe_oleacc.lib"
    "${guest_dir}/uxframe_imm32.lib" "${guest_dir}/dde_user32.lib"
    "${guest_dir}/metafile_gdi32.lib" "${guest_dir}/uxframe_comctl32.lib" "${guest_dir}/richedit_user32.lib"
    "${guest_dir}/gdipaths_gdi32.lib")
function(win64_surface name expected)
    win64_fixture(${name} SOURCE "${gui_tests}/${name}.c" SUBSYSTEM windows
        LIBS ${surface_libs} HEADERS "${api_header}")
    add_test(NAME win64_gui_${name} COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
        "$<TARGET_FILE:transmute-win64>" "${guest_dir}/${name}.exe" "${CMAKE_CURRENT_BINARY_DIR}"
        "${expected}" ${ARGN})
    set_tests_properties(win64_gui_${name} PROPERTIES TIMEOUT 90)
endfunction()
win64_surface(popup "GUI popup menus OK" "class=#32768 command 201" "class=#32768 close"
    "class=#32768 command 301" "class=#32768 command 402")
win64_surface(gdiplus "GDI+ flat API OK")
win64_surface(brushes "GUI pattern brushes OK")
win64_surface(queue "GUI message queue waits OK")
win64_surface(shapes "GUI region shapes OK")
win64_surface(printing "GUI printing and palettes OK")
win64_surface(usermisc "GUI user32 miscellany OK")
win64_surface(textmetrics "GUI text metrics OK")
win64_surface(commdlg "GUI common dialogs OK" "class=Edit text 10,20,30" "class=#32770 command 1"
    "class=#32770 command 2" "class=Edit text Courier New, 12, bold" "class=#32770 command 1"
    "class=#32770 command 1" "class=#32770 command 2")
win64_surface(mdi "GUI MDI and scrolling OK")
win64_surface(imaging "GUI imaging OK")
win64_surface(curves "GUI curves OK")
win64_surface(uxframe "GUI theme, DWM, oleacc and frames OK")
win64_surface(dde "GUI DDE OK")
win64_surface(metafile "GUI metafiles OK")
win64_surface(richedit "GUI RichEdit OK")
win64_surface(richedit_com "GUI RichEdit COM OK")
win64_surface(gdipaths "GUI paths and text info OK")
win64_fixture(gdicore SOURCE "${gui_tests}/gdicore.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/gdicore_gdi32.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_gdicore COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gdicore.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "GUI drawing core OK")
set_tests_properties(win64_gui_gdicore PROPERTIES TIMEOUT 90)
win64_fixture(gditext SOURCE "${gui_tests}/gditext.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/user32.lib" "${guest_dir}/gditext_gdi32.lib"
    HEADERS "${api_header}" "${guest_source}/testfont.h")
add_test(NAME win64_gui_gditext COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/gditext.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "GUI fonts and text layout OK")
set_tests_properties(win64_gui_gditext PROPERTIES TIMEOUT 90)
win64_fixture(dwinterop SOURCE "${gui_tests}/dwinterop.c" SUBSYSTEM windows
    LIBS ${surface_libs} "${guest_dir}/dwinterop_gdi32.lib" "${guest_dir}/dwrite.lib" HEADERS "${api_header}")
add_test(NAME win64_gui_dwinterop COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/dwinterop.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "GUI DirectWrite interop OK")
set_tests_properties(win64_gui_dwinterop PROPERTIES TIMEOUT 90)
win64_fixture(dwguest SOURCE "${gui_tests}/dwguest.c" SUBSYSTEM windows
    LIBS "${kernel_lib}" "${guest_dir}/gdi32.lib" "${guest_dir}/dwrite.lib" "${guest_dir}/d2d.lib"
    HEADERS "${api_header}" "${guest_source}/testfont.h")
add_test(NAME win64_gui_dwguest COMMAND "${Python3_EXECUTABLE}" -B "${gui_tests}/surface.py"
    "$<TARGET_FILE:transmute-win64>" "${guest_dir}/dwguest.exe" "${CMAKE_CURRENT_BINARY_DIR}"
    "GUI guest fonts OK")
set_tests_properties(win64_gui_dwguest PROPERTIES TIMEOUT 90)
