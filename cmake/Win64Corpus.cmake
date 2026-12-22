# Keep the original FX program bodies and known answers in one place. The
# generated units use freestanding declarations and our SDK-free entry code.
set(corpus_src "${PROJECT_SOURCE_DIR}/tests/fx/corpus/src")
set(corpus_local "${PROJECT_SOURCE_DIR}/tests/win64/corpus")
win64_import_library(fx_kernel32 "${corpus_local}")
win64_import_library(fx_msvcrt "${corpus_local}")
win64_import_library(fx_synch "${corpus_local}")

function(win64_corpus name)
    set(file "${corpus_src}/${name}.c")
    set(unit "${guest_dir}/fx_${name}.c")
    set(target "fx_${name}")
    set(entry main)
    set(dll "")
    set(link_flags "")
    set(flags "-I${corpus_local}" -fno-vectorize -fno-slp-vectorize -fno-unroll-loops)
    set(libraries "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
    set(headers "${corpus_local}/compat.h")
    if(name STREQUAL "tls" OR name STREQUAL "threads")
        set(file "${corpus_src}/${name}.cpp")
        set(unit "${guest_dir}/fx_${name}.cpp")
        list(APPEND flags -std=c++20 -fno-exceptions -fno-rtti)
        list(APPEND headers "${corpus_local}/thread_api.h")
        if(name STREQUAL "tls")
            list(APPEND headers "${corpus_local}/tls_start.h")
            list(APPEND link_flags /include:_tls_used)
        else()
            list(APPEND headers "${corpus_local}/sync_win32.hpp")
            # The address waits come from their API set, as on Windows.
            list(APPEND libraries "${guest_dir}/fx_synch.lib")
        endif()
    elseif(name STREQUAL "fxcorpus_dll")
        set(target fxcorpus_dll)
        set(dll DLL)
        set(entry dll_start)
        list(APPEND link_flags /include:_tls_used "/def:${corpus_src}/fxcorpus_dll.def")
        list(APPEND headers "${corpus_local}/dll_start.h" "${corpus_src}/fxcorpus_dll.def")
    elseif(name STREQUAL "win32_callbacks")
        list(APPEND headers "${corpus_local}/thread_api.h" "${corpus_local}/callback_api.h")
    elseif(name STREQUAL "seh")
        list(APPEND flags -fms-extensions -funwind-tables -fexceptions -fasync-exceptions)
        list(APPEND headers "${corpus_local}/exceptions.h")
    elseif(name STREQUAL "dll_user")
        list(APPEND libraries "${guest_dir}/fxcorpus_dll.lib")
    endif()
    add_custom_command(OUTPUT "${unit}"
        COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/prepare.py" "${file}" "${unit}"
        DEPENDS "${file}" "${corpus_local}/prepare.py" "${corpus_local}/adapt.py" "${corpus_src}/fxcorpus_dll.h"
        VERBATIM)
    win64_fixture("${target}" ${dll} SOURCE "${unit}" ENTRY "${entry}" FLAGS ${flags}
        HEADERS ${headers} LIBS ${libraries} LINK_FLAGS ${link_flags})
    if(name STREQUAL "fxcorpus_dll")
        return()
    elseif(name STREQUAL "dynload")
        add_dependencies(win64_fixture_fx_dynload win64_fixture_fxcorpus_dll)
    endif()
    add_test(NAME "win64_corpus_${name}"
        COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py"
            "$<TARGET_FILE:transmute-win64>" "${guest_dir}/${target}.exe"
            "${PROJECT_SOURCE_DIR}/tests/fx/corpus/expected/${name}.txt"
            "${CMAKE_CURRENT_BINARY_DIR}")
    set_tests_properties("win64_corpus_${name}" PROPERTIES TIMEOUT 380)
endfunction()

foreach(program fxcorpus_dll dll_user dynload file_io seh tls threads win32_callbacks)
    win64_corpus("${program}")
endforeach()

win64_fixture(fx_boundary SOURCE "${corpus_local}/boundary.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" "${corpus_local}/exceptions.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_dependencies(win64_fixture_fx_boundary win64_fixture_fx_dll_user)
add_test(NAME win64_corpus_boundary
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/boundary.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}" "${PROJECT_SOURCE_DIR}/tests/fx/corpus/expected/dll_user.txt"
        "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_boundary PROPERTIES TIMEOUT 60)

win64_fixture(fx_apc SOURCE "${corpus_local}/apc.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" "${corpus_local}/callback_api.h" "${corpus_local}/thread_api.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_test(NAME win64_corpus_apc
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_apc.exe" "${corpus_local}/apc.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_apc PROPERTIES TIMEOUT 20)

win64_import_library(fx_user32 "${corpus_local}")
win64_fixture(fx_wsprintf SOURCE "${corpus_local}/wsprintf.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" "${corpus_local}/exceptions.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib" "${guest_dir}/fx_user32.lib")
add_test(NAME win64_corpus_wsprintf
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_wsprintf.exe" "${corpus_local}/wsprintf.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_wsprintf PROPERTIES TIMEOUT 20)

win64_import_library(fx_locale "${corpus_local}")
win64_fixture(fx_locale SOURCE "${corpus_local}/locale.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" "${corpus_local}/exceptions.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib" "${guest_dir}/fx_locale.lib")
add_test(NAME win64_corpus_locale
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_locale.exe" "${corpus_local}/locale.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_locale PROPERTIES TIMEOUT 20)
win64_test(locale_tests corpus/locale_tests.cpp win64_runtime)

win64_fixture(fx_winsock SOURCE "${corpus_local}/winsock.c" ENTRY main
    HEADERS "${corpus_local}/compat.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_test(NAME win64_corpus_winsock
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_winsock.exe" "${corpus_local}/winsock.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_winsock PROPERTIES TIMEOUT 20)

win64_import_library(fx_native "${corpus_local}")
foreach(name messages native os_version random completion providers certificates duplicate page_targets stdio topology hot_paths placeholders child_control shlwapi base_apps ole_objects media_timers file_rules http_local late_services sync_rules shared_handles process_limit commit_limit registry_tools image_section api_hooks code_pages)
    win64_fixture("fx_${name}" SOURCE "${corpus_local}/${name}.c" ENTRY main
        HEADERS "${corpus_local}/compat.h" "${corpus_local}/exceptions.h"
        LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib" "${guest_dir}/fx_native.lib")
    set(installed)
    if(name MATCHES "^(child_control|base_apps|shared_handles|process_limit|image_section)$") # they use their own file
        set(installed --installed)
    endif()
    add_test(NAME "win64_corpus_${name}"
        COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
            "${guest_dir}/fx_${name}.exe" "${corpus_local}/${name}.txt" "${CMAKE_CURRENT_BINARY_DIR}"
            ${installed})
    set_tests_properties("win64_corpus_${name}" PROPERTIES TIMEOUT 20)
endforeach()
set_tests_properties(win64_corpus_shared_handles PROPERTIES TIMEOUT 60)
set_tests_properties(win64_corpus_process_limit PROPERTIES ENVIRONMENT "TRANSMUTE_MAX_PROCESSES=4")
set_tests_properties(win64_corpus_commit_limit PROPERTIES ENVIRONMENT "TRANSMUTE_COMMIT_LIMIT=256")
add_dependencies(win64_fixture_fx_late_services win64_fixture_fxcorpus_dll)
set_tests_properties(win64_corpus_hot_paths PROPERTIES TIMEOUT 120)

win64_fixture(fx_time_zones SOURCE "${corpus_local}/time_zones.c" ENTRY main HEADERS "${corpus_local}/compat.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib" "${guest_dir}/fx_native.lib")
add_test(NAME win64_corpus_time_zones
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/time_zones.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_time_zones.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_time_zones PROPERTIES TIMEOUT 120)

set(WIN64_NODE "${PROJECT_SOURCE_DIR}/artifacts/win64/node/node.exe" CACHE FILEPATH
    "Optional Windows x64 Node v24.24.0 executable from scripts/win64/fetch-node.sh")
foreach(workload version eval v8 wasm)
    foreach(engine interp jit)
        set(test_name "win64_node_${workload}_${engine}")
        add_test(NAME "${test_name}"
            COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/node.py" "$<TARGET_FILE:transmute-win64>"
                "${workload}" --engine "${engine}" --exe "${WIN64_NODE}")
        set_tests_properties("${test_name}" PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
    endforeach()
endforeach()

foreach(engine interp jit)
    add_test(NAME win64_node_watch_${engine}
        COMMAND "${Python3_EXECUTABLE}" -B "${corpus_local}/node_files.py" "$<TARGET_FILE:transmute-win64>"
            --watch --engine "${engine}" --exe "${WIN64_NODE}")
    set_tests_properties(win64_node_watch_${engine} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
endforeach()

foreach(workload files workers spawn)
    foreach(engine interp jit)
        set(test_name "win64_node_${workload}_${engine}")
        add_test(NAME "${test_name}"
            COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/node_${workload}.py" "$<TARGET_FILE:transmute-win64>"
                --engine "${engine}" --exe "${WIN64_NODE}")
        set_tests_properties("${test_name}" PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
    endforeach()
endforeach()

win64_fixture(fx_function_tables SOURCE "${corpus_local}/function_tables.c" ENTRY main
    FLAGS -funwind-tables HEADERS "${corpus_local}/compat.h" "${corpus_local}/exceptions.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_test(NAME win64_corpus_function_tables
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_function_tables.exe" "${corpus_local}/function_tables.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_function_tables PROPERTIES TIMEOUT 20)

win64_fixture(fx_sections SOURCE "${corpus_local}/sections.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" "${corpus_local}/exceptions.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_test(NAME win64_corpus_sections
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/sections.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_sections.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_sections PROPERTIES TIMEOUT 65)

win64_import_library(fx_byte_locks "${corpus_local}")
win64_fixture(fx_byte_locks SOURCE "${corpus_local}/byte_locks.c" ENTRY main
    HEADERS "${corpus_local}/compat.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib" "${guest_dir}/fx_byte_locks.lib")
add_test(NAME win64_corpus_byte_locks
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_byte_locks.exe" "${corpus_local}/byte_locks.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_byte_locks PROPERTIES TIMEOUT 20)

win64_import_library(fx_pending_moves "${corpus_local}")
win64_fixture(fx_pending_moves SOURCE "${corpus_local}/pending_moves.c" ENTRY main
    HEADERS "${corpus_local}/compat.h"
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/advapi32.lib" "${guest_dir}/fx_pending_moves.lib")
add_test(NAME win64_corpus_pending_moves
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/pending_moves.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_pending_moves.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_pending_moves PROPERTIES TIMEOUT 65)

win64_import_library(fx_wide_streams "${corpus_local}")
win64_fixture(fx_wide_streams SOURCE "${corpus_local}/wide_streams.c" ENTRY main
    LIBS "${kernel_lib}" "${guest_dir}/fx_wide_streams.lib")
add_test(NAME win64_corpus_wide_streams
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/wide_streams.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_wide_streams.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_wide_streams PROPERTIES TIMEOUT 30)

win64_test(streams_tests runtime/streams_tests.cpp win64_runtime)

# Not a test: nanoseconds per service call (docs/HANDOFF_MACOS_WIN64.md).
win64_fixture(bench_services SOURCE "${PROJECT_SOURCE_DIR}/tests/win64/bench/services.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")

win64_fixture(fx_stream_files SOURCE "${corpus_local}/stream_files.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_test(NAME win64_corpus_stream_files
    COMMAND "${Python3_EXECUTABLE}" -B "${corpus_local}/stream_files.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_stream_files.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_stream_files PROPERTIES TIMEOUT 50)

win64_fixture(fx_app_services SOURCE "${corpus_local}/app_services.c" ENTRY main
    HEADERS "${corpus_local}/compat.h" FLAGS -funwind-tables
    LIBS "${guest_dir}/fx_kernel32.lib" "${guest_dir}/fx_msvcrt.lib")
add_test(NAME win64_corpus_app_services
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_app_services.exe" "${corpus_local}/app_services.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_app_services PROPERTIES TIMEOUT 30)

win64_fixture(fx_stdio_exit SOURCE "${corpus_local}/stdio_exit.c" ENTRY entry
    LIBS "${kernel_lib}" "${guest_dir}/fx_wide_streams.lib")
add_test(NAME win64_corpus_stdio_exit
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/stdio_exit.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_stdio_exit.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_stdio_exit PROPERTIES TIMEOUT 60)

win64_import_library(fx_formatting "${corpus_local}")
win64_fixture(fx_formatting SOURCE "${corpus_local}/formatting.c" ENTRY main
    LIBS "${kernel_lib}" "${guest_dir}/fx_formatting.lib")
add_test(NAME win64_corpus_formatting
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_formatting.exe" "${corpus_local}/formatting.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_formatting PROPERTIES TIMEOUT 20)

win64_import_library(fx_process_ids "${corpus_local}")
win64_fixture(fx_process_ids SOURCE "${corpus_local}/process_ids.c" ENTRY entry
    LIBS "${guest_dir}/fx_process_ids.lib")
add_test(NAME win64_corpus_process_ids
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/process_ids.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_process_ids.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_process_ids PROPERTIES TIMEOUT 60)

win64_import_library(fx_ctype "${corpus_local}")
win64_fixture(fx_ctype SOURCE "${corpus_local}/ctype.c" ENTRY main
    LIBS "${guest_dir}/fx_ctype.lib")
add_test(NAME win64_corpus_ctype
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_ctype.exe" "${corpus_local}/ctype.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_ctype PROPERTIES TIMEOUT 20)

win64_import_library(fx_crt_locale "${corpus_local}")
win64_fixture(fx_crt_locale SOURCE "${corpus_local}/crt_locale.c" ENTRY main
    LIBS "${kernel_lib}" "${guest_dir}/fx_crt_locale.lib")
add_test(NAME win64_corpus_crt_locale
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_crt_locale.exe" "${corpus_local}/crt_locale.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_crt_locale PROPERTIES TIMEOUT 20)

set(WIN64_PYTHON35 "${PROJECT_SOURCE_DIR}/artifacts/win64/blender279/python35.dll" CACHE FILEPATH
    "Optional Windows x64 CPython 3.5.3 DLL from scripts/win64/fetch-python353.sh")
set(WIN64_PYTHON353_SOURCE "${PROJECT_SOURCE_DIR}/artifacts/win64/python353/Python-3.5.3.tar.xz" CACHE FILEPATH
    "Optional PSF source archive for CPython's matching pure Python standard library")
win64_import_library(fx_python35 "${corpus_local}")
win64_fixture(fx_python_embed SOURCE "${corpus_local}/python_embed.c" ENTRY entry
    LIBS "${guest_dir}/fx_python35.lib" "${guest_dir}/fx_wide_streams.lib")
add_test(NAME win64_python_version
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/python_embed.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_python_embed.exe" "${CMAKE_CURRENT_BINARY_DIR}"
        "${WIN64_PYTHON35}" "${WIN64_PYTHON353_SOURCE}" version)
set_tests_properties(win64_python_version PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 40)
add_test(NAME win64_python_embed
    COMMAND "${Python3_EXECUTABLE}" -B "${corpus_local}/python_embed.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_python_embed.exe" "${CMAKE_CURRENT_BINARY_DIR}"
        "${WIN64_PYTHON35}" "${WIN64_PYTHON353_SOURCE}" embed)
set_tests_properties(win64_python_embed PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)

win64_import_library(fx_console "${corpus_local}")
win64_fixture(fx_console SOURCE "${corpus_local}/console.c" ENTRY entry
    LIBS "${guest_dir}/fx_console.lib")
add_test(NAME win64_corpus_console
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/verify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_console.exe" "${corpus_local}/console.txt" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_console PROPERTIES TIMEOUT 20)

win64_test(console_tests runtime/console_tests.cpp win64_runtime)

win64_import_library(fx_crt_time "${corpus_local}")
# Text conversions follow the Universal CRT; older runtimes print less.
win64_import_library(fx_crt_text "${corpus_local}")
win64_fixture(fx_crt_time SOURCE "${corpus_local}/crt_time.c" ENTRY main
    LIBS "${kernel_lib}" "${guest_dir}/fx_crt_time.lib" "${guest_dir}/fx_crt_text.lib")
add_test(NAME win64_corpus_crt_time
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/crt_time.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_crt_time.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_crt_time PROPERTIES TIMEOUT 40)

win64_test(crt_time_tests runtime/crt_time_tests.cpp win64_runtime)

win64_import_library(fx_registry_enum "${corpus_local}")
win64_fixture(fx_registry_enum SOURCE "${corpus_local}/registry_enum.c" ENTRY entry
    LIBS "${kernel_lib}" "${guest_dir}/fx_registry_enum.lib")
add_test(NAME win64_corpus_registry_enum
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/registry_enum.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_registry_enum.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_registry_enum PROPERTIES TIMEOUT 90)

win64_test(crt_locale_tests runtime/crt_locale_tests.cpp win64_runtime)

win64_import_library(fx_registry_notify "${corpus_local}")
win64_fixture(fx_registry_notify SOURCE "${corpus_local}/registry_notify.c" ENTRY entry
    LIBS "${kernel_lib}" "${guest_dir}/fx_registry_notify.lib")
add_test(NAME win64_corpus_registry_notify
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/registry_notify.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_registry_notify.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_registry_notify PROPERTIES TIMEOUT 60)

win64_import_library(fx_file_info "${corpus_local}")
win64_fixture(fx_file_info SOURCE "${corpus_local}/file_info.c" ENTRY entry
    LIBS "${kernel_lib}" "${guest_dir}/fx_file_info.lib")
add_test(NAME win64_corpus_file_info
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/file_info.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_file_info.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_file_info PROPERTIES TIMEOUT 40)

win64_fixture(fx_file_lifetime SOURCE "${corpus_local}/file_lifetime.c" ENTRY entry
    LIBS "${kernel_lib}" "${guest_dir}/fx_file_info.lib")
add_test(NAME win64_corpus_file_lifetime
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/file_lifetime.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_file_lifetime.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_file_lifetime PROPERTIES TIMEOUT 40)

win64_import_library(fx_directory_changes "${corpus_local}")
win64_fixture(fx_directory_changes SOURCE "${corpus_local}/directory_changes.c" ENTRY entry
    LIBS "${guest_dir}/fx_directory_changes.lib")
add_test(NAME win64_corpus_directory_changes
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/directory_changes.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_directory_changes.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_directory_changes PROPERTIES TIMEOUT 60)

win64_test(directory_changes_tests runtime/directory_changes_tests.cpp win64_files)

win64_import_library(fx_nt_open "${corpus_local}")
win64_fixture(fx_nt_open SOURCE "${corpus_local}/nt_open.c" ENTRY entry
    LIBS "${kernel_lib}" "${guest_dir}/fx_nt_open.lib")
add_test(NAME win64_corpus_nt_open
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/nt_open.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_nt_open.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_nt_open PROPERTIES TIMEOUT 40)

win64_test(nt_open_tests runtime/nt_open_tests.cpp win64_files)

win64_import_library(fx_file_copy "${corpus_local}")
win64_fixture(fx_file_copy SOURCE "${corpus_local}/file_copy.c" ENTRY entry
    LIBS "${guest_dir}/fx_file_copy.lib")
add_test(NAME win64_corpus_file_copy
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/file_copy.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_file_copy.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_file_copy PROPERTIES TIMEOUT 40)

win64_fixture(fx_file_copy_lifetime SOURCE "${corpus_local}/file_copy_lifetime.c" ENTRY entry
    LIBS "${kernel_lib}" "${crt_lib}" "${guest_dir}/fx_file_copy.lib"
    FLAGS -fms-extensions -funwind-tables -fexceptions -fasync-exceptions)
add_test(NAME win64_corpus_file_copy_lifetime
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/file_copy_lifetime.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_file_copy_lifetime.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_file_copy_lifetime PROPERTIES TIMEOUT 75)

win64_test(file_copy_tests runtime/file_copy_tests.cpp win64_files)

win64_import_library(fx_file_replace "${corpus_local}")
win64_fixture(fx_file_replace SOURCE "${corpus_local}/file_replace.c" ENTRY entry
    LIBS "${guest_dir}/fx_file_replace.lib")
add_test(NAME win64_corpus_file_replace
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/file_replace.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_file_replace.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_file_replace PROPERTIES TIMEOUT 40)

win64_test(file_replace_tests runtime/file_replace_tests.cpp win64_files)

win64_import_library(fx_volume "${corpus_local}")
win64_import_library(fx_nt_volume "${corpus_local}")
win64_fixture(fx_volume SOURCE "${corpus_local}/volume.c" ENTRY entry
    LIBS "${guest_dir}/fx_volume.lib" "${guest_dir}/fx_nt_volume.lib")
add_test(NAME win64_corpus_volume
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/volume.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_volume.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_volume PROPERTIES TIMEOUT 40)

win64_test(volume_tests runtime/volume_tests.cpp win64_files)

win64_import_library(fx_reopen "${corpus_local}")
win64_fixture(fx_reopen SOURCE "${corpus_local}/reopen.c" ENTRY entry
    LIBS "${guest_dir}/fx_reopen.lib")
add_test(NAME win64_corpus_reopen
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/reopen.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_reopen.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_reopen PROPERTIES TIMEOUT 40)

win64_test(reopen_tests runtime/reopen_tests.cpp win64_files)

win64_import_library(fx_nt_pipe "${corpus_local}")
win64_import_library(fx_win_pipe "${corpus_local}")
win64_fixture(fx_nt_pipe SOURCE "${corpus_local}/nt_pipe.c" ENTRY entry
    LIBS "${guest_dir}/fx_nt_pipe.lib" "${guest_dir}/fx_win_pipe.lib")
add_test(NAME win64_corpus_nt_pipe
    COMMAND "${Python3_EXECUTABLE}" "${corpus_local}/nt_pipe.py" "$<TARGET_FILE:transmute-win64>"
        "${guest_dir}/fx_nt_pipe.exe" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(win64_corpus_nt_pipe PROPERTIES TIMEOUT 40)

win64_test(nt_pipe_tests runtime/nt_pipe_tests.cpp win64_runtime)
