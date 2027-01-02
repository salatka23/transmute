# The native target uses the Apple SDK. Only the test fixtures use LLVM's
# Windows target and COFF linker. No Windows SDK or system import libs.
# Catch calls to newer macOS APIs without a runtime availability check.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-Werror=unguarded-availability)
endif()
add_library(win64_host
    src/win64/host/darwin/guard_faults.cpp
    src/win64/host/darwin/jit_arena.cpp
    src/win64/host/darwin/memory.cpp)
target_include_directories(win64_host PUBLIC src)
target_compile_options(win64_host PRIVATE -Wall -Wextra -Wpedantic)

add_library(win64_pe src/fx/loader/pe.cpp src/win64/loader/pe.cpp src/win64/loader/datafile.cpp)
target_link_libraries(win64_pe PUBLIC win64_host)
target_compile_options(win64_pe PRIVATE -Wall -Wextra -Wpedantic)

add_library(win64_managed src/win64/managed/metadata.cpp src/win64/managed/binding.cpp
    src/win64/managed/heap.cpp src/win64/managed/managed.cpp)
target_link_libraries(win64_managed PUBLIC win64_pe)
target_compile_options(win64_managed PRIVATE -Wall -Wextra -Wpedantic)

add_library(win64_oracle src/win64/x64/decode.cpp src/win64/x64/interpret.cpp src/win64/x64/simd.cpp
    src/win64/x64/x87.cpp src/win64/x64/binary80.cpp)
target_link_libraries(win64_oracle PUBLIC win64_host)
target_compile_options(win64_oracle PRIVATE -Wall -Wextra -Wpedantic)

add_library(win64_engine src/win64/engine.cpp src/win64/abi/guest.cpp
    src/win64/jit/chain.cpp src/win64/jit/block.cpp src/win64/jit/helpers.cpp src/win64/jit/loop.cpp src/win64/jit/calls.cpp src/win64/jit/neon.cpp src/win64/jit/neon_fp.cpp src/win64/jit/integer.cpp)
target_link_libraries(win64_engine PUBLIC win64_oracle)
target_compile_options(win64_engine PRIVATE -Wall -Wextra -Wpedantic)
add_library(win64_seh src/win64/abi/seh.cpp src/win64/abi/jump.cpp src/win64/abi/cxx_eh.cpp)
target_link_libraries(win64_seh PUBLIC win64_engine win64_pe)
target_compile_options(win64_seh PRIVATE -Wall -Wextra -Wpedantic)
add_library(win64_vm src/win64/runtime/vm.cpp src/win64/runtime/small_heap.cpp src/win64/host/darwin/metrics.cpp)
target_link_libraries(win64_vm PUBLIC win64_engine)
target_compile_options(win64_vm PRIVATE -Wall -Wextra -Wpedantic)
add_library(win64_files src/win64/runtime/files.cpp src/win64/host/darwin/files.cpp
    src/win64/runtime/directory_changes.cpp src/win64/host/darwin/directory_changes.cpp
    src/win64/host/darwin/sections.cpp src/win64/runtime/image_layout.cpp src/win64/host/darwin/byte_locks.cpp
    src/win64/runtime/file_api.cpp src/win64/runtime/object_names.cpp src/win64/runtime/completion.cpp src/win64/runtime/nt_file.cpp
    src/win64/runtime/nt_open.cpp src/win64/runtime/file_copy.cpp src/win64/runtime/registry.cpp
    src/win64/runtime/registry_defaults.cpp
    src/win64/runtime/time_zone.cpp src/win64/host/darwin/time_zone.cpp)
target_link_libraries(win64_files PUBLIC win64_engine win64_vm)
target_compile_options(win64_files PRIVATE -Wall -Wextra -Wpedantic)

enable_language(OBJCXX)
add_library(win64_gui src/win64/gui/gui.cpp src/win64/gui/desktop.cpp src/win64/gui/menus.cpp
    src/win64/gui/bitmaps.cpp src/win64/gui/dib.cpp src/win64/gui/gdi_text.cpp src/win64/gui/offscreen.mm src/win64/gui/fonts.mm src/win64/gui/font_tables.mm src/win64/gui/glyphs.mm
    src/win64/gui/dwrite.cpp src/win64/gui/dwrite_core.cpp src/win64/gui/dwrite_design.mm src/win64/gui/dwrite_fonts.cpp
    src/win64/gui/dwrite_analysis.cpp src/win64/gui/dwrite_layout.cpp src/win64/gui/dwrite_render.cpp src/win64/gui/unicode.cpp
    src/win64/gui/uniscribe.cpp src/win64/gui/uniscribe_items.cpp
    src/win64/gui/d2d.cpp src/win64/gui/d2d_canvas.cpp src/win64/gui/d2d_geometry.cpp
    src/win64/gui/d2d_resources.cpp src/win64/gui/d2d_target.cpp src/win64/gui/spooler.cpp
    src/win64/gui/characters.cpp src/win64/gui/stations.cpp
    src/win64/gui/accessibility.cpp src/win64/gui/dde.cpp src/win64/gui/metafiles.cpp
    src/win64/gui/richedit.cpp src/win64/gui/richedit_rtf.cpp
    src/win64/gui/richedit_com.cpp src/win64/gui/richedit_tom.cpp src/win64/gui/richedit_host.cpp
    src/win64/gui/richedit_typelib.cpp src/win64/gui/controls.cpp)
set_target_properties(win64_gui PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
target_compile_options(win64_gui PRIVATE -Wall -Wextra -Wpedantic "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_link_libraries(win64_gui PUBLIC win64_engine PRIVATE win64_files win64_vm objc)

add_library(win64_graphics src/win64/graphics/graphics.cpp src/win64/graphics/dxbc.cpp
    src/win64/graphics/d3dcompiler.cpp
    src/win64/graphics/d3d12.cpp
    src/win64/graphics/d3d9.cpp src/win64/graphics/d3d9_shader.cpp src/win64/graphics/d3d8.cpp
    src/win64/graphics/d3d10.cpp
    src/win64/graphics/ddraw.cpp src/win64/graphics/ddraw_pixels.cpp src/win64/graphics/d3d7.cpp
    src/win64/graphics/vertex_processing.cpp
    src/win64/graphics/metal.mm src/win64/graphics/gl.cpp src/win64/graphics/gl_core.cpp
    src/win64/graphics/devices.cpp
    src/win64/graphics/vulkan.cpp src/win64/graphics/vulkan_layer.mm)
set_target_properties(win64_graphics PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
target_compile_options(win64_graphics PRIVATE -Wall -Wextra -Wpedantic "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_link_libraries(win64_graphics PUBLIC win64_engine win64_vm PRIVATE win64_gui objc)
# vulkan-1.dll loads MoltenVK at run time (scripts/win64/fetch-moltenvk.sh).
set(TRANSMUTE_MOLTENVK "${PROJECT_SOURCE_DIR}/artifacts/tools/moltenvk/current/libMoltenVK.dylib"
    CACHE FILEPATH "Default host Vulkan driver for the guest vulkan-1.dll")
set_source_files_properties(src/win64/graphics/vulkan.cpp PROPERTIES
    COMPILE_DEFINITIONS "TRANSMUTE_MOLTENVK_DEFAULT=\"${TRANSMUTE_MOLTENVK}\"")
# d3dcompiler_47.dll loads libvkd3d-shader at run time (scripts/win64/fetch-vkd3d-shader.sh).
set(TRANSMUTE_VKD3D_SHADER "${PROJECT_SOURCE_DIR}/artifacts/tools/vkd3d-shader/current/libvkd3d-shader.dylib"
    CACHE FILEPATH "Default host HLSL compiler library for d3dcompiler_47.dll")
set_source_files_properties(src/win64/graphics/d3dcompiler.cpp PROPERTIES
    COMPILE_DEFINITIONS "TRANSMUTE_VKD3D_SHADER_DEFAULT=\"${TRANSMUTE_VKD3D_SHADER}\"")
# Opt-in third-party Direct3D for `--d3d dxvk` / `--d3d vkd3d`, fetched by
# scripts/win64/fetch-dxvk.sh and scripts/win64/fetch-vkd3d-proton.sh.
set(TRANSMUTE_DXVK "${PROJECT_SOURCE_DIR}/artifacts/win64/dxvk/current"
    CACHE PATH "Default DXVK x64 DLL directory for --d3d dxvk")
set(TRANSMUTE_VKD3D_PROTON "${PROJECT_SOURCE_DIR}/artifacts/win64/vkd3d-proton/current"
    CACHE PATH "Default vkd3d-proton x64 DLL directory for --d3d vkd3d")
set_source_files_properties(src/win64/main.cpp PROPERTIES COMPILE_DEFINITIONS
    "TRANSMUTE_DXVK_DEFAULT=\"${TRANSMUTE_DXVK}\";TRANSMUTE_VKD3D_DEFAULT=\"${TRANSMUTE_VKD3D_PROTON}\"")

# Generate Unicode property pages from the build host's public Unicode
# database. The native runner never embeds Python or loads Windows data.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(unicode_pages "${CMAKE_CURRENT_BINARY_DIR}/generated/unicode_types.inc")
add_custom_command(OUTPUT "${unicode_pages}"
    COMMAND "${Python3_EXECUTABLE}" -I -B "${PROJECT_SOURCE_DIR}/scripts/win64/unicode-types.py" "${unicode_pages}"
    DEPENDS "${PROJECT_SOURCE_DIR}/scripts/win64/unicode-types.py" VERBATIM)
set_source_files_properties(src/win64/runtime/text.cpp PROPERTIES
    OBJECT_DEPENDS "${unicode_pages}" INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}/generated")
# The XML declarations of the SDK, for the library that assembly.cpp loads.
# An unrelated pkg-config install can point at an older set of headers.
if(EXISTS "${CMAKE_OSX_SYSROOT}/usr/include/libxml2/libxml/parser.h" AND
   EXISTS "${CMAKE_OSX_SYSROOT}/usr/lib/libxml2.tbd")
    add_library(LibXml2::LibXml2 UNKNOWN IMPORTED)
    set_target_properties(LibXml2::LibXml2 PROPERTIES
        IMPORTED_LOCATION "${CMAKE_OSX_SYSROOT}/usr/lib/libxml2.tbd"
        INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_OSX_SYSROOT}/usr/include/libxml2")
else()
    find_package(LibXml2 REQUIRED)
endif()
add_library(win64_runtime "${unicode_pages}" src/win64/runtime/runtime.cpp src/win64/runtime/modules.cpp
    src/win64/runtime/fallback_services.cpp
    src/win64/runtime/app_services.cpp src/win64/runtime/shell_strings.cpp
    src/win64/runtime/managed.cpp
    src/win64/runtime/system_exports.cpp src/win64/runtime/desktop_services.cpp
    src/win64/runtime/version.cpp src/win64/runtime/resources.cpp
    src/win64/runtime/text.cpp src/win64/runtime/code_pages.cpp src/win64/runtime/automation.cpp src/win64/runtime/com_array.cpp
    src/win64/runtime/com_dispatch.cpp src/win64/runtime/com_variant.cpp
    src/win64/runtime/com_typelib.cpp
    src/win64/runtime/typelib_format.cpp src/win64/runtime/com_typeinfo.cpp src/win64/runtime/com_error.cpp
    src/win64/runtime/system_services.cpp src/win64/runtime/loopback.cpp src/win64/runtime/loopback_group.cpp
    src/win64/runtime/network.cpp src/win64/runtime/host_sockets.cpp src/win64/runtime/resolver.cpp src/win64/runtime/cert_store.cpp
    src/win64/runtime/crypt32_codec.cpp src/win64/runtime/der.cpp src/win64/runtime/sspi.cpp
    src/win64/runtime/interfaces.cpp src/win64/runtime/http_client.cpp src/win64/runtime/cookies.cpp src/win64/runtime/http_apps.cpp src/win64/host/darwin/tls.cpp
    src/win64/runtime/message.cpp src/win64/runtime/urls.cpp
    src/win64/runtime/platform.cpp src/win64/runtime/locale.cpp
    src/win64/runtime/locales.cpp src/win64/runtime/collation.cpp
    src/win64/host/darwin/cache.cpp src/win64/host/darwin/digest.cpp src/win64/host/darwin/crypto.cpp src/win64/host/darwin/decimal.cpp
    src/win64/runtime/shell.cpp src/win64/runtime/environment.cpp
    src/win64/runtime/clipboard.cpp src/win64/runtime/com_clipboard.cpp src/win64/runtime/com_drag.cpp
    src/win64/runtime/com.cpp src/win64/runtime/com_activation.cpp
    src/win64/runtime/com_builtin.cpp src/win64/runtime/com_shell.cpp src/win64/runtime/com_dialog.cpp
    src/win64/runtime/com_wic.cpp src/win64/runtime/com_bmp.cpp
    src/win64/runtime/com_jpeg.cpp src/win64/host/darwin/wic.mm
    src/win64/runtime/com_marshal.cpp src/win64/runtime/com_operations.cpp
    src/win64/runtime/com_native.cpp src/win64/runtime/com_stream.cpp src/win64/runtime/com_storage.cpp src/win64/runtime/com_propvariant.cpp src/win64/runtime/com_persist.cpp
    src/win64/runtime/process.cpp src/win64/runtime/jobs.cpp src/win64/runtime/nt_thread.cpp src/win64/runtime/toolhelp.cpp src/win64/runtime/psapi.cpp
    src/win64/host/darwin/process.cpp src/win64/host/darwin/shared.cpp src/win64/runtime/handles.cpp src/win64/runtime/system_tools.cpp src/win64/runtime/registry_tools.cpp src/win64/host/darwin/pipe_directory.cpp src/win64/runtime/named_pipes.cpp src/win64/runtime/mailslots.cpp
    src/win64/runtime/nt_io.cpp
    src/win64/runtime/console.cpp
    src/win64/runtime/library_paths.cpp src/win64/runtime/assembly.cpp
    src/win64/runtime/format.cpp src/win64/runtime/streams.cpp src/win64/runtime/stl_sync.cpp
    src/win64/runtime/crt.cpp src/win64/runtime/compat.cpp src/win64/runtime/compat_system.cpp src/win64/runtime/winrt.cpp src/win64/runtime/nt_strings.cpp src/win64/runtime/kernel_core.cpp src/win64/runtime/shlwapi_text.cpp src/win64/runtime/com_bind.cpp
    src/win64/runtime/profile.cpp src/win64/runtime/compat_shell.cpp src/win64/runtime/fibers.cpp src/win64/runtime/security.cpp src/win64/runtime/kernel_extra.cpp src/win64/runtime/system_extra.cpp src/win64/runtime/shared_data.cpp src/win64/runtime/crt_math.cpp src/win64/runtime/crt_strings.cpp
    src/win64/runtime/crt_extra.cpp src/win64/runtime/cxx_support.cpp src/win64/runtime/msvcp_streams.cpp
    src/win64/runtime/crt_signals.cpp src/win64/runtime/crt_time.cpp
    src/win64/runtime/crt_numbers.cpp src/win64/runtime/crt_ctype.cpp src/win64/runtime/crt_locale.cpp
    src/win64/runtime/exceptions.cpp src/win64/runtime/function_tables.cpp
    src/win64/runtime/nt_objects.cpp
    src/win64/runtime/nt_rtl.cpp
    src/win64/runtime/nt_registry.cpp
    src/win64/runtime/security_apps.cpp
    src/win64/runtime/icon_files.cpp
    src/win64/runtime/advapi_apps.cpp
    src/win64/runtime/nt_files.cpp
    src/win64/runtime/crt_services.cpp src/win64/runtime/number.cpp src/win64/runtime/key_pairs.cpp
    src/win64/runtime/cng.cpp
    src/win64/runtime/capi.cpp
    src/win64/runtime/cert_keys.cpp
    src/win64/runtime/crypt_text.cpp
    src/win64/runtime/crt_multibyte.cpp
    src/win64/runtime/tls.cpp src/win64/runtime/threads.cpp src/win64/runtime/user_sync.cpp
    src/win64/runtime/hot_services.cpp src/win64/runtime/once.cpp
    src/win64/runtime/thread_pool.cpp
    src/win64/runtime/crt_apps.cpp src/win64/runtime/crt_complex.cpp src/win64/runtime/platform_apps.cpp
    src/win64/runtime/memory_apps.cpp src/win64/runtime/library_apps.cpp
    src/win64/runtime/resource_update.cpp
    src/win64/runtime/survey_apps.cpp src/win64/runtime/ole_objects.cpp
    src/win64/runtime/ole_pictures.cpp src/win64/runtime/ole_monikers.cpp src/win64/runtime/ole_apps.cpp
    src/win64/runtime/base_apps.cpp src/win64/runtime/child_control.cpp
    src/win64/runtime/dbghelp.cpp
    src/win64/runtime/service_table.cpp src/win64/runtime/msvcp_memory.cpp src/win64/runtime/kernel_apps.cpp
    src/win64/runtime/dnsapi.cpp src/win64/runtime/accounts.cpp
    src/win64/runtime/desktop_apps.cpp src/win64/runtime/winrt_classes.cpp
    src/win64/runtime/pool_apps.cpp src/win64/runtime/icu.cpp)
target_include_directories(win64_runtime SYSTEM PRIVATE
    $<TARGET_PROPERTY:LibXml2::LibXml2,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(win64_runtime PRIVATE objc)
# Video for Windows, the audio compression manager and the other media DLLs.
target_sources(win64_runtime PRIVATE
    src/win64/media/core.cpp src/win64/media/dib.cpp src/win64/media/video_codecs.cpp src/win64/media/audio_codecs.cpp
    src/win64/media/vfw.cpp src/win64/media/drawdib.cpp src/win64/media/acm.cpp src/win64/media/guest_file.cpp src/win64/media/avi.cpp src/win64/media/avifile.cpp
    src/win64/media/wave.cpp src/win64/media/midi_synth.cpp src/win64/media/midi.cpp src/win64/media/winmm.cpp src/win64/media/mmio.cpp src/win64/media/player.cpp src/win64/media/mp3_object.cpp src/win64/media/mpeg_clip.cpp src/win64/media/mci.cpp src/win64/media/mciwnd.cpp
    src/win64/media/dinput.cpp src/win64/media/dinput_pad.cpp src/win64/media/joystick.cpp
    src/win64/media/controllers.cpp src/win64/media/controllers_host.mm
    src/win64/media/xinput.cpp
    src/win64/media/capture.cpp
    src/win64/media/asf.cpp
    src/win64/media/container.cpp
    src/win64/media/mf_attributes.cpp
    src/win64/media/mf_types.cpp
    src/win64/media/mf_queue.cpp
    src/win64/media/mf_buffer.cpp
    src/win64/media/mf_clock.cpp
    src/win64/media/mf_topology.cpp
    src/win64/media/mf_loader.cpp
    src/win64/media/mf_renderer.cpp
    src/win64/media/mf_audio_renderer.cpp
    src/win64/media/mf_video_renderer.cpp
    src/win64/media/mf_grabber.cpp
    src/win64/media/mf_sequencer.cpp
    src/win64/media/mf_session.cpp
    src/win64/media/mf_mixing.cpp
    src/win64/media/mf_display.cpp
    src/win64/media/evr_surface.cpp src/win64/media/evr_mixer.cpp src/win64/media/evr_presenter.cpp src/win64/media/evr_host.cpp
    src/win64/media/mfplay.cpp
    src/win64/media/network_list.cpp
    src/win64/media/ds.cpp
    src/win64/media/ds_sample.cpp
    src/win64/media/ds_clock.cpp
    src/win64/media/ds_seeking.cpp
    src/win64/media/ds_source.cpp
    src/win64/media/ds_split.cpp
    src/win64/media/ds_mpeg.cpp
    src/win64/media/ds_device.cpp
    src/win64/media/ds_dispatch.cpp
    src/win64/media/ds_grabber.cpp
    src/win64/media/ds_capture.cpp
    src/win64/media/ds_mux.cpp
    src/win64/media/ds_compressor.cpp
    src/win64/media/ds_graph.cpp
    src/win64/media/ds_transform.cpp
    src/win64/media/ds_decoders.cpp
    src/win64/media/ds_dmo.cpp
    src/win64/media/ds_module.cpp
    src/win64/media/ds_render.cpp
    src/win64/media/ds_sound_renderer.cpp
    src/win64/media/ds_video_renderer.cpp
    src/win64/media/ds_vmr.cpp
    src/win64/media/ds_evr.cpp
    src/win64/media/am_multimedia.cpp
    src/win64/media/am_filter.cpp
    src/win64/media/am_stream.cpp
    src/win64/media/am_audio.cpp
    src/win64/media/am_draw.cpp
    src/win64/media/ds_window.cpp
    src/win64/media/mf_copier.cpp
    src/win64/media/mf_picture.cpp
    src/win64/media/mf_presentation.cpp
    src/win64/media/mf_http.cpp
    src/win64/media/mf_source.cpp
    src/win64/media/mf_stream.cpp
    src/win64/media/mf_transform.cpp
    src/win64/media/transform.cpp
    src/win64/media/mf_sound.cpp
    src/win64/media/mf_video.cpp
    src/win64/media/mf_chain.cpp
    src/win64/media/mf_reader.cpp
    src/win64/media/mf_sink.cpp
    src/win64/media/mf_writer.cpp
    src/win64/media/muxer.cpp
    src/win64/media/mp4_muxer.cpp
    src/win64/media/sound.cpp
    src/win64/media/raster.cpp
    src/win64/media/h264.cpp
    src/win64/media/host_codec.cpp
    src/win64/media/mp4.cpp
    src/win64/media/propsys.cpp
    src/win64/media/registry.cpp
    src/win64/media/dmo.cpp
    src/win64/media/dsound.cpp src/win64/media/dsound_effects.cpp src/win64/media/dsound_mixer.cpp
    src/win64/media/xaudio2.cpp src/win64/media/xapo.cpp src/win64/media/x3daudio.cpp src/win64/media/mmdevice.cpp src/win64/media/audio_session.cpp
    src/win64/media/audio_client.cpp src/win64/media/dxva2.cpp)
# GDI+ flat API: the objects and their drawing, then the functions by topic.
target_sources(win64_runtime PRIVATE src/win64/gui/gdiplus.cpp
    src/win64/gui/gdiplus_path.cpp src/win64/gui/gdiplus_brush.cpp src/win64/gui/gdiplus_image.cpp
    src/win64/gui/gdiplus_text.cpp src/win64/gui/gdiplus_draw.cpp
    src/win64/gui/gdiplus_api_graphics.cpp src/win64/gui/gdiplus_api_paths.cpp
    src/win64/gui/gdiplus_api_brushes.cpp src/win64/gui/gdiplus_api_images.cpp src/win64/gui/gdiplus_api_text.cpp)
target_link_libraries(win64_runtime PUBLIC win64_engine win64_pe win64_managed win64_vm win64_files win64_seh win64_gui win64_graphics)
target_compile_options(win64_runtime PRIVATE -Wall -Wextra -Wpedantic "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
add_executable(transmute-win64 src/win64/main.cpp)
target_link_libraries(transmute-win64 PRIVATE win64_runtime)
# Keep every framework, ICU, libxml2, libresolv and zlib out of the launch
# dependencies: darwin_framework.hpp loads each on first use. The executable
# links only the C, C++ and Objective-C runtimes.
target_link_options(transmute-win64 PRIVATE "LINKER:-dead_strip")
target_compile_options(transmute-win64 PRIVATE -Wall -Wextra -Wpedantic)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Release normally ends in -O3 already. Keep those ccache keys intact
    # and override size-oriented toolchain defaults only on hot sources.
    string(REGEX MATCHALL "-O([0-3szg]|fast)?" win64_release_opts "${CMAKE_CXX_FLAGS_RELEASE}")
    if(NOT win64_release_opts MATCHES "(^|;)-O3$")
        set_property(SOURCE
            src/win64/engine.cpp src/win64/x64/decode.cpp
            src/win64/jit/chain.cpp src/win64/jit/block.cpp src/win64/jit/helpers.cpp
            src/win64/jit/loop.cpp src/win64/jit/calls.cpp src/win64/jit/neon.cpp
            src/win64/jit/neon_fp.cpp src/win64/jit/integer.cpp
            src/win64/runtime/hot_services.cpp src/win64/runtime/streams.cpp
            src/win64/runtime/handles.cpp src/win64/runtime/vm.cpp
            src/win64/runtime/files.cpp src/win64/host/darwin/files.cpp
            src/win64/runtime/threads.cpp src/win64/runtime/small_heap.cpp
            src/win64/runtime/text.cpp src/win64/runtime/locale.cpp
            src/win64/runtime/environment.cpp src/win64/runtime/registry.cpp
            src/win64/host/darwin/cache.cpp src/win64/loader/pe.cpp
            src/win64/runtime/modules.cpp src/win64/host/darwin/memory.cpp
            APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Release>:-O3>")
    endif()
    unset(win64_release_opts)
    # Mach-O already supports dead stripping individual functions and data
    # via subsections_via_symbols. Localize the archives at the final link
    # so their other consumers (including the tests) are unaffected. Only
    # the CLI uses -Os, leaving the hot runtime and JIT at Release's -O3.
    target_compile_options(transmute-win64 PRIVATE
        "$<$<CONFIG:Release>:-Os>"
        -fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections)
    # Strip only the final distribution image. Keep the UUID (cache
    # identity), unwind tables and RTTI (guest fault reporting) intact.
    target_link_options(transmute-win64 PRIVATE
        "$<$<CONFIG:Release,MinSizeRel>:LINKER:-no_exported_symbols,-dead_strip_dylibs,-x,-S>")
endif()

if(BUILD_TESTING)
    add_test(NAME win64_deployment COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/host/deployment.py"
        "$<TARGET_FILE:transmute-win64>" "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    function(win64_test name file)
        add_executable(win64_${name} tests/win64/${file})
        target_link_libraries(win64_${name} PRIVATE ${ARGN})
        add_test(NAME win64_${name} COMMAND win64_${name})
        set_tests_properties(win64_${name} PROPERTIES TIMEOUT 30)
    endfunction()
    win64_test(seh_tests abi/seh_tests.cpp win64_seh)
    win64_test(graphics_tests graphics/graphics_tests.cpp win64_graphics)
    win64_test(dxbc_tests graphics/dxbc_tests.cpp win64_graphics)
    win64_test(d3d10_tests graphics/d3d10_tests.cpp win64_graphics)
    win64_test(d3d11_state_tests graphics/d3d11_state_tests.cpp win64_graphics)
    win64_test(d3d12_tests graphics/d3d12_tests.cpp win64_graphics)
    win64_test(cgl_chooser_tests graphics/cgl_chooser_tests.cpp win64_graphics)
    win64_test(metal_probe graphics/metal_probe.cpp win64_graphics)
    # The standalone probe also calls CGL directly.
    win64_test(gl_probe graphics/gl_probe.cpp win64_graphics "-framework OpenGL")
    set_tests_properties(win64_gl_probe PROPERTIES SKIP_RETURN_CODE 77)
    win64_test(service_tests runtime/service_tests.cpp win64_runtime)
    win64_test(managed_io_tests runtime/managed_io_tests.cpp win64_runtime)
    win64_test(midi_tests runtime/midi_tests.cpp win64_runtime)
    win64_test(wic_host com/wic_host.cpp win64_runtime)
    win64_test(presentation_tests gui/presentation_tests.cpp win64_runtime)
    set(presentation_home "${CMAKE_CURRENT_BINARY_DIR}/presentation-home")
    file(MAKE_DIRECTORY "${presentation_home}")
    set_tests_properties(win64_presentation_tests PROPERTIES
        ENVIRONMENT "HOME=${presentation_home};CFFIXED_USER_HOME=${presentation_home};TMPDIR=${presentation_home}")
    win64_test(environment_tests runtime/environment_tests.cpp win64_runtime)
    win64_test(process_tests runtime/process_tests.cpp win64_runtime)
    win64_test(threads_tests runtime/threads_tests.cpp win64_runtime)
    win64_test(registry_tests runtime/registry_tests.cpp win64_files)
    win64_test(vm_tests runtime/vm_tests.cpp win64_vm)
    # Exercise heap growth, VirtualAlloc, decommit and SMC with the
    # alternate placement policy as well as the default address space.
    add_test(NAME win64_guarded_vm_tests COMMAND win64_vm_tests)
    set_tests_properties(win64_guarded_vm_tests PROPERTIES
        ENVIRONMENT "TRANSMUTE_GUARD_WINDOW=1" TIMEOUT 30)
    win64_test(file_api_tests runtime/file_api_tests.cpp win64_files)
    win64_test(files_tests runtime/files_tests.cpp win64_files)
    win64_test(loops jit/loops.cpp win64_engine)
    win64_test(indexed jit/indexed.cpp win64_engine)
    win64_test(vector_loops jit/vector_loops.cpp win64_engine)
    win64_test(calls jit/calls.cpp win64_engine)
    win64_test(differential jit/differential.cpp win64_engine)
    win64_test(conditions jit/conditions.cpp win64_engine)
    win64_test(status jit/status.cpp win64_engine)
    win64_test(chaining jit/chaining.cpp win64_engine)
    win64_test(sequences jit/sequences.cpp win64_engine)
    win64_test(chain_flags jit/chain_flags.cpp win64_engine)
    win64_test(arena jit/arena.cpp win64_engine)
    win64_test(interplay jit/interplay.cpp win64_engine)
    win64_test(atomic_jit_tests x64/atomic_jit_tests.cpp win64_engine)
    win64_test(string_jit_tests x64/string_jit_tests.cpp win64_engine)
    add_executable(win64_jit_stress tests/win64/x64/jit_stress.cpp)
    target_link_libraries(win64_jit_stress PRIVATE win64_engine)
    add_test(NAME win64_jit_stress COMMAND win64_jit_stress 0x12345eed 20000)
    set_tests_properties(win64_jit_stress PROPERTIES TIMEOUT 60)
    win64_test(integer_jit_tests x64/integer_jit_tests.cpp win64_engine)
    win64_test(fault_tests x64/fault_tests.cpp win64_engine)
    win64_test(encoding_tests x64/encoding_tests.cpp win64_engine)
    win64_test(xstate_tests x64/xstate_tests.cpp win64_engine)
    win64_test(frame_tests x64/frame_tests.cpp win64_engine)
    win64_test(step_tests abi/step_tests.cpp win64_engine)
    win64_test(ordering_tests x64/ordering_tests.cpp win64_engine)
    win64_test(neon_fp_tests x64/neon_fp_tests.cpp win64_engine)
    win64_test(half_tests x64/half_tests.cpp win64_engine)
    win64_test(neon_tests x64/neon_tests.cpp win64_engine)
    win64_test(gather_tests x64/gather_tests.cpp win64_engine)
    win64_test(simd_tests x64/simd_tests.cpp win64_oracle)
    win64_test(x87_tests x64/x87_tests.cpp win64_engine)
    win64_test(mmx_tests x64/mmx_tests.cpp win64_engine)
    add_test(NAME win64_binary80_reference COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/win64/x64/binary80_reference.py"
        "$<TARGET_FILE:win64_x87_tests>" 4096)
    set_tests_properties(win64_binary80_reference PROPERTIES TIMEOUT 30)
    add_test(NAME win64_transcendental_reference COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/x64/transcendental_reference.py"
        "$<TARGET_FILE:win64_x87_tests>")
    set_tests_properties(win64_transcendental_reference PROPERTIES TIMEOUT 45)
    add_test(NAME win64_trig_reference COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/x64/trig_reference.py"
        "$<TARGET_FILE:win64_x87_tests>")
    set_tests_properties(win64_trig_reference PROPERTIES TIMEOUT 45)
    add_test(NAME win64_fma_reference COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/x64/fma_reference.py"
        "$<TARGET_FILE:win64_neon_fp_tests>" 12000)
    set_tests_properties(win64_fma_reference PROPERTIES TIMEOUT 45)
    add_test(NAME win64_conversion_reference COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/x64/conversion_reference.py"
        "$<TARGET_FILE:win64_neon_fp_tests>")
    set_tests_properties(win64_conversion_reference PROPERTIES TIMEOUT 60)
    add_test(NAME win64_arithmetic_reference COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/win64/x64/arithmetic_reference.py"
        "$<TARGET_FILE:win64_neon_fp_tests>")
    set_tests_properties(win64_arithmetic_reference PROPERTIES TIMEOUT 60)
    win64_test(oracle_tests x64/oracle_tests.cpp win64_oracle)
    win64_test(decoder_stress x64/decoder_stress.cpp win64_oracle)
    win64_test(pe_tests loader/pe_tests.cpp win64_pe)
    win64_test(fault_probe host/fault_probe.cpp win64_host)
    win64_test(memory_tests host/memory_tests.cpp win64_host)
    win64_test(jit_probe host/jit_probe.cpp win64_host)
    add_test(NAME win64_hardened_jit COMMAND sh
        "${PROJECT_SOURCE_DIR}/tests/win64/host/hardened_jit.sh"
        "$<TARGET_FILE:win64_jit_probe>" "${CMAKE_CURRENT_BINARY_DIR}")
    option(TRANSMUTE_WIN64_FIXTURES "Build PE guest fixtures and fixture-dependent Win64 tests" ON)
    if(TRANSMUTE_WIN64_FIXTURES)
        include(cmake/Win64Fixtures.cmake)
        # This test compares its results with CoreFoundation's directly.
        target_link_libraries(win64_crt_locale_tests PRIVATE "-framework CoreFoundation")
        add_test(NAME win64_m1_compute COMMAND "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/win64/compute.py" "$<TARGET_FILE:transmute-win64>"
            "${guest_dir}/compute.exe")
    endif()
endif()

# Results do not depend on where the machine is.
get_property(win64_tests DIRECTORY PROPERTY TESTS)
if(win64_tests)
    set_property(TEST ${win64_tests} APPEND PROPERTY ENVIRONMENT "TRANSMUTE_TIME_ZONE=UTC")
endif()
