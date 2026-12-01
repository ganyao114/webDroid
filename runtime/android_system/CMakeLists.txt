get_filename_component(wa_default_aosp17 "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/aosp17"
    ABSOLUTE)
set(AOSP17_SOURCE_DIR "${wa_default_aosp17}" CACHE PATH "Read-only AOSP android-17.0.0_r1 source tree")

if(IS_DIRECTORY "${AOSP17_SOURCE_DIR}")
    include(../../cmake/Aosp17Core.cmake)
    include(../../cmake/Aosp17ArtHGraph.cmake)
    include(../../cmake/Aosp17UiFramework.cmake)
    target_link_libraries(aosp17_ui_jni PRIVATE wa_guest_audio)
    include(BinderRuntime.cmake)
    include(UpstreamLauncher.cmake)
    option(WA_VERIFY_LAUNCHER_DEX "Verify the system APK DEX files during Launcher boot" ON)
    # Compile AOSP translation units independently of SwiftVM's fmt.
    add_library(wa_android_system_apk OBJECT apk_loader.cpp apk_dex.cpp apk_entry_reader.cpp)
    target_include_directories(wa_android_system_apk PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../../include" ../linker_ffi)
    target_link_libraries(wa_android_system_apk PRIVATE aosp17_libandroidfw aosp17_art_hgraph wa_libkern)
    add_library(wa_android_system_binder OBJECT binder_service_entry.cpp)
    target_link_libraries(wa_android_system_binder PRIVATE
        aosp17_servicemanager aosp17_libbinder aosp17_libandroidfw)
    aosp17_servicemanager_generate_aidl(wa_android_system_binder PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/aidl" android/wasm
        PackageRecord IPackageManagerLite ActivityState IActivityManagerLite)

    find_program(WA_JAR_EXECUTABLE jar NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    get_target_property(wa_framework_classes aosp17_framework_core WA_FRAMEWORK_CLASSES)
    cmake_path(CONVERT "${wa_framework_classes};${WA_ANDROID_JAR}" TO_NATIVE_PATH_LIST wa_systemui_classpath)
    set(wa_systemui_host "${CMAKE_CURRENT_BINARY_DIR}/systemui-host")
    set(wa_systemui_host_dex "${wa_systemui_host}/systemui_host_dex.inc")
    add_custom_command(OUTPUT "${wa_systemui_host_dex}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${wa_systemui_host}/classes"
        COMMAND "${WA_JAVAC_EXECUTABLE}" --release 17 -proc:none -encoding UTF-8
            -classpath "${wa_systemui_classpath}" -d "${wa_systemui_host}/classes"
            "${CMAKE_CURRENT_SOURCE_DIR}/LauncherSystemUi.java"
        COMMAND "${WA_JAR_EXECUTABLE}" cf "${wa_systemui_host}/host.jar"
            -C "${wa_systemui_host}/classes" .
        COMMAND "${WA_D8_EXECUTABLE}" --release --min-api 26 --lib "${WA_ANDROID_JAR}"
            --classpath "${wa_framework_classes}" --output "${wa_systemui_host}" "${wa_systemui_host}/host.jar"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/embed_systemui_host.py"
            "${wa_systemui_host}/classes.dex" "${wa_systemui_host_dex}"
        DEPENDS aosp17_framework_core "${wa_framework_classes}" "${WA_ANDROID_JAR}"
            LauncherSystemUi.java embed_systemui_host.py
            "${WA_JAVAC_EXECUTABLE}" "${WA_JAR_EXECUTABLE}" "${WA_D8_EXECUTABLE}"
        COMMENT "Compiling the window adapter for the upstream SystemUI APK"
        VERBATIM)
    set(wa_launcher_runtime_sources art_sf_entry.cpp launcher_session_entry.cpp "${wa_systemui_host_dex}")
    add_library(wa_android_system_foreground STATIC foreground_activity_entry.cpp
        hybrid_native_runtime.cpp hybrid_jni_bridge.cpp guest_zlib.cpp guest_media.cpp guest_media_jni.cpp guest_window.cpp)
    target_include_directories(wa_android_system_foreground PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
        PRIVATE ../linker_ffi ../../tools/ffi_gen/generated
                "${AOSP17_SOURCE_DIR}/frameworks/base/core/jni/include")
    target_link_libraries(wa_android_system_foreground PUBLIC wa_hal_surfaceflinger
        PRIVATE wa_android_system_apk aosp17_ui_jni aosp17_libandroidfw wa_linker_ffi wa_hal_browser)
    option(WA_PROFILE_BOOT_HOTSPOTS "Measure per-symbol host calls and per-entry APK inflation" OFF)
    if(WA_PROFILE_BOOT_HOTSPOTS)
        target_compile_definitions(wa_android_system_foreground PRIVATE WA_PROFILE_BOOT_HOTSPOTS=1)
    endif()
    if(BUILD_TESTING)
        target_compile_definitions(wa_android_system_foreground PRIVATE WA_FOREGROUND_TESTING=1)
        target_sources(wa_android_system_foreground PRIVATE
            ../../tests/m19_vlc_main_libvlc/vlc_probe.cpp)
    endif()
endif()

if(EMSCRIPTEN)
    set(runtime_methods HEAPU8,wasmMemory)
    set(exports
        _malloc _free _wa_dbt_free_buffer _wa_kern_set_ui_thread
        _wa_system_load _wa_system_destroy _wa_system_demo_init _wa_system_demo_render_frame
        _wa_system_demo_generate_audio _wa_system_bind_audio _wa_system_map_memory
        _wa_system_read_memory _wa_system_read_pixels _wa_system_compile _wa_system_get_stats
        _wa_system_jit_begin_render _wa_system_jit_handle_exit _wa_system_jit_cancel_render
        _wa_system_jit_compile_pc _wa_system_jit_numeric_lambda
        _wa_system_mmu_read8 _wa_system_mmu_read16 _wa_system_mmu_read32 _wa_system_mmu_read64
        _wa_system_mmu_write8 _wa_system_mmu_write16 _wa_system_mmu_write32 _wa_system_mmu_write64
        _wa_jit_registry_init _wa_jit_registry_lookup _wa_jit_registry_reserve
        _wa_jit_registry_publish
    )
    if(TARGET wa_android_system_apk)
        string(APPEND runtime_methods ",FS,mmapAlloc")
        target_compile_options(aosp17_art_interp PRIVATE -ffunction-sections -fdata-sections)
        # Android's liblog supplies these C symbols in the unified runtime. The
        # HAL's NDK routes still use wa_android_log for guest console output.
        target_compile_definitions(wa_hal_browser PRIVATE
            __android_log_write=wa_hal_log_write __android_log_print=wa_hal_log_print)
        list(APPEND exports
            _wa_system_open_apk _wa_system_close_apk _wa_system_apk_info _wa_system_apk_is_legacy_cube
            _wa_system_apk_is_legacy_cube_file
            _wa_system_apk_compile_dex _wa_system_apk_dex_stats
            _wa_system_apk_load_native _wa_system_apk_set_backing_file)
        list(APPEND exports
            _wa_system_binder_attach _wa_system_servicemanager_start _wa_system_servicemanager_pump
            _wa_system_server_start _wa_system_server_pump
            _wa_system_client_install_apk _wa_system_client_query_launcher
            _wa_system_client_resolve_home_activity _wa_system_client_get_package_info
            _wa_system_client_start_activity _wa_system_client_start_home_activity
            _wa_system_client_get_top_activity _wa_system_client_finish_top_activity)
        list(APPEND exports
            _wa_system_art_create _wa_system_art_destroy _wa_system_art_load_dex
            _wa_system_art_register_resource_natives _wa_system_art_mount_apk
            _wa_system_art_call_static_int _wa_system_art_call_static_string _wa_system_art_call_static_void
            _wa_system_art_last_error _wa_system_art_stats_json _wa_system_art_gc_collect
            _wa_system_art_set_gc_paused _wa_system_art_set_inline_caches_enabled
            _wa_system_launcher_create _wa_system_launcher_destroy _wa_system_launcher_sf_ctx
            _wa_system_launcher_load_framework_dex _wa_system_launcher_load_framework_fallback_dex
            _wa_system_launcher_set_framework_res_apk
            _wa_system_launcher_install_apk _wa_system_launcher_install_apk_file _wa_system_launcher_load_systemui_apk
            _wa_system_launcher_boot_apk _wa_system_launcher_stage_apk
            _wa_system_launcher_boot_staged_apk _wa_system_launcher_tick
            _wa_system_launcher_resize _wa_system_launcher_pause _wa_system_launcher_resume
            _wa_system_launcher_set_gesture_navigation _wa_system_launcher_consume_recents
            _wa_system_launcher_touch_navigation
            _wa_system_launcher_send_home _wa_system_launcher_send_back _wa_system_launcher_state_json
            _wa_system_launcher_open_all_apps
            _wa_system_launcher_consume_launch _wa_system_launcher_last_error
            _wa_system_app_create _wa_system_app_destroy _wa_system_app_sf_ctx
            _wa_system_app_load_framework_dex _wa_system_app_load_framework_fallback_dex
            _wa_system_app_set_framework_res_apk _wa_system_app_install_package_catalog_apk
            _wa_system_app_install_package_catalog_apk_file
            _wa_system_app_boot_apk _wa_system_app_boot_apk_file _wa_system_app_tick _wa_system_app_pump_workers _wa_system_app_resize
            _wa_system_app_sync_data _wa_system_app_sync_preferences
            _wa_system_app_send_back _wa_system_app_frame_info _wa_system_app_state_json _wa_system_app_last_error
            _wa_system_app_read_webview_file
            _wa_art_jit_cache_abi _wa_system_app_flush_java_jit_cache
            _wa_system_sf_init _wa_system_sf_ctx _wa_system_sf_destroy
            _wa_sf_create _wa_sf_destroy _wa_sf_begin _wa_sf_set_layer _wa_sf_remove_layer
            _wa_sf_commit _wa_sf_abort _wa_sf_frame_acquire _wa_sf_frame_release _wa_sf_retain_identical_frames
            _wa_sf_frame_layers _wa_sf_frame_list _wa_sf_bitmaps
            _wa_bitmap_put _wa_bitmap_remove _wa_bitmap_acquire _wa_bitmap_release _wa_bitmap_pixels _wa_bitmap_generation
            _wa_sf_input _wa_sf_vsync _wa_sf_vsync_read _wa_sf_vsync_write _wa_sf_font_metrics
            _wa_input_push _wa_input_poll
            _wa_sf_codec_requests _wa_sf_active_codec_requests _wa_sf_codec_events
            _wa_sf_webview_requests _wa_sf_webview_events
            _wa_canvas_begin _wa_canvas_draw_color _wa_canvas_end)
        if(BUILD_TESTING)
            list(APPEND exports _wa_canvas_measure_text _wa_test_vlc_abi _wa_test_vlc_labels _wa_test_vlc_media)
        endif()
    endif()
    list(JOIN exports "," exports)

    function(wa_add_android_system_wasm target memory stack)
        add_executable(${target} system_entry.cpp)
        target_sources(${target} PRIVATE ../linker_ffi/native_worker_browser.cpp)
        target_include_directories(${target} PRIVATE ../linker_ffi)
        target_compile_options(${target} PRIVATE -pthread)
        target_link_options(${target} PRIVATE -pthread -Wl,--wrap=emscripten_futex_wait -sDEFAULT_PTHREAD_STACK_SIZE=524288
            "-sPTHREAD_POOL_SIZE=(Module['waDbtNativeWorkerCount']||0)")
        set_target_properties(${target} PROPERTIES SUFFIX ".mjs"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
        target_link_libraries(${target} PRIVATE wa_libkern wa_linker_ffi wa_hal_browser svm_wasm
            svm_arm32_numeric svm_arm64_numeric)
        target_link_options(${target} PRIVATE
            --no-entry -O3 -flto=thin
            -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=web,worker,node
            -sUSE_WEBGL2=1 -sFULL_ES3=1 -sOFFSCREENCANVAS_SUPPORT=1 -sSHARED_MEMORY=1
            -sALLOW_MEMORY_GROWTH=0 "-sINITIAL_MEMORY=${memory}" "-sSTACK_SIZE=${stack}"
            -sABORTING_MALLOC=0
            "-sEXPORTED_FUNCTIONS=${exports}" "-sEXPORTED_RUNTIME_METHODS=${runtime_methods}")
        if(TARGET wa_android_system_apk)
            add_dependencies(${target} wa_upstream_launcher_assets)
            target_sources(${target} PRIVATE ${wa_launcher_runtime_sources})
            target_include_directories(${target} PRIVATE "${wa_systemui_host}")
            target_link_libraries(${target} PRIVATE wa_android_system_apk wa_android_system_binder
                wa_android_system_foreground aosp17_ui_jni aosp17_libandroidfw)
            target_compile_definitions(${target} PRIVATE WA_VERIFY_LAUNCHER_DEX=$<BOOL:${WA_VERIFY_LAUNCHER_DEX}>)
            target_compile_options(${target} PRIVATE -ffunction-sections -fdata-sections)
            # Accept caller-owned vproc memory through the Emscripten loader.
            target_link_options(${target} PRIVATE -sIMPORTED_MEMORY=1)
        else()
            target_link_options(${target} PRIVATE -sFILESYSTEM=0)
        endif()
    endfunction()

    wa_add_android_system_wasm(android_system 268435456 1048576)
    if(TARGET wa_android_system_apk)
        option(WA_BUILD_LARGE_APK "Build the separate large-APK Wasm32 runtime" ON)
    endif()
    if(TARGET wa_android_system_apk AND WA_BUILD_LARGE_APK)
        set(WA_LARGE_APK_MEMORY_MIB 768 CACHE STRING "Fixed Wasm32 heap size for large APKs in MiB")
        math(EXPR wa_large_apk_memory "${WA_LARGE_APK_MEMORY_MIB} * 1024 * 1024")
        # ART-to-JNI callbacks and cooperative guest thread dispatch share
        # this stack with the interpreter. Reserve space for their nesting.
        wa_add_android_system_wasm(android_system_large ${wa_large_apk_memory} 8388608)
        # Each foreground worker chooses its fixed imported heap. The Wasm
        # module can accept larger heaps without enabling memory growth.
        target_link_options(android_system_large PRIVATE -sSTACK_OVERFLOW_CHECK=1
            -sMAXIMUM_MEMORY=4294967296)

        # The large profile needs Bionic's existing fts wrappers. Emscripten's
        # musl sysroot does not supply fts(3), so link the portable implementation.
        FetchContent_Declare(wa_musl_fts
            URL https://codeload.github.com/void-linux/musl-fts/tar.gz/refs/tags/v1.2.7
            URL_HASH SHA256=49ae567a96dbab22823d045ffebe0d6b14b9b799925e9ca9274d47d26ff482a6)
        FetchContent_MakeAvailable(wa_musl_fts)
        file(CONFIGURE OUTPUT "${wa_musl_fts_BINARY_DIR}/config.h"
            CONTENT "#define HAVE_DIRFD 1\n#define HAVE_DECL_MAX 1\n")
        add_library(wa_wasm_fts STATIC "${wa_musl_fts_SOURCE_DIR}/fts.c")
        target_compile_definitions(wa_wasm_fts PRIVATE _GNU_SOURCE)
        target_include_directories(wa_wasm_fts PUBLIC "${wa_musl_fts_SOURCE_DIR}"
            PRIVATE "${wa_musl_fts_BINARY_DIR}")

        # Build the existing file thunks with fts enabled for this module.
        # Keep the toolchain macros and the shared linker library as configured.
        set(bionic_files "${CMAKE_CURRENT_SOURCE_DIR}/../linker_ffi/bionic_files.cpp")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${bionic_files}")
        file(READ "${bionic_files}" bionic_files_source)
        string(REGEX REPLACE "#if !defined\\(__EMSCRIPTEN__\\)\n([^\n]*(fts|FileTree)[^\n]*)"
            "#if 1\n\\1" bionic_files_source "${bionic_files_source}")
        set(bionic_files_fts "${CMAKE_CURRENT_BINARY_DIR}/bionic_files_fts.cpp")
        file(CONFIGURE OUTPUT "${bionic_files_fts}" CONTENT "@bionic_files_source@" @ONLY)
        target_sources(android_system_large PRIVATE "${bionic_files_fts}")
        target_include_directories(android_system_large PRIVATE ../linker_ffi ../softmmu_opfs)
        target_link_libraries(android_system_large PRIVATE wa_wasm_fts)
    endif()
else()
    add_library(wa_android_system STATIC system_entry.cpp)
    target_include_directories(wa_android_system PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(wa_android_system PUBLIC wa_libkern wa_linker_ffi
        PRIVATE wa_hal_browser svm_wasm svm_arm32_numeric svm_arm64_numeric)
    if(TARGET wa_android_system_apk)
        add_dependencies(wa_android_system wa_upstream_launcher_assets)
        target_link_libraries(wa_android_system PRIVATE wa_android_system_apk wa_android_system_binder
            wa_android_system_foreground)
        target_sources(wa_android_system PRIVATE ${wa_launcher_runtime_sources})
        target_include_directories(wa_android_system PRIVATE "${wa_systemui_host}")
        target_compile_definitions(wa_android_system PRIVATE WA_VERIFY_LAUNCHER_DEX=$<BOOL:${WA_VERIFY_LAUNCHER_DEX}>)
        target_link_libraries(wa_android_system PRIVATE aosp17_ui_jni aosp17_libandroidfw
            PUBLIC wa_hal_surfaceflinger)
    endif()
endif()

if(BUILD_TESTING AND TARGET wa_android_system_apk)
    add_subdirectory(../../tests/m6_apk_chrome_e2e "${CMAKE_BINARY_DIR}/tests/m6_apk_chrome_e2e")
    add_subdirectory(../../tests/m7_system_binder_e2e "${CMAKE_BINARY_DIR}/tests/m7_system_binder_e2e")
    if(EMSCRIPTEN OR NOT EXISTS "${CMAKE_SOURCE_DIR}/third_party/aosp17/frameworks/base/libs/androidfw")
        add_subdirectory(../../tests/m7_aosp17_art_interp "${CMAKE_BINARY_DIR}/tests/m7_aosp17_art_interp")
    endif()
    add_subdirectory(../../tests/m8_art_perf_and_unified "${CMAKE_BINARY_DIR}/tests/m8_art_perf_and_unified")
    if(EMSCRIPTEN OR NOT EXISTS "${CMAKE_SOURCE_DIR}/third_party/aosp17/frameworks/base/libs/androidfw")
        add_subdirectory(../../tests/m8_aosp17_ui_framework "${CMAKE_BINARY_DIR}/tests/m8_aosp17_ui_framework")
        add_subdirectory(../../tests/m8_aosp17_launcher3_apk "${CMAKE_BINARY_DIR}/tests/m8_aosp17_launcher3_apk")
    endif()
    add_subdirectory(../../tests/m9_aosp17_launcher3_boot "${CMAKE_BINARY_DIR}/tests/m9_aosp17_launcher3_boot")
    add_subdirectory(../../tests/m10_upstream_launcher3 "${CMAKE_BINARY_DIR}/tests/m10_upstream_launcher3")
    add_subdirectory(../../tests/m10_upstream_systemui "${CMAKE_BINARY_DIR}/tests/m10_upstream_systemui")
    add_subdirectory(../../tests/m14_upstream_settings "${CMAKE_BINARY_DIR}/tests/m14_upstream_settings")
    add_subdirectory(../../tests/m14_upstream_apps "${CMAKE_BINARY_DIR}/tests/m14_upstream_apps")
    add_subdirectory(../../tests/m16_commercial_apk_compat "${CMAKE_BINARY_DIR}/tests/m16_commercial_apk_compat")
    add_subdirectory(../../tests/m17_hybrid_art_ndk "${CMAKE_BINARY_DIR}/tests/m17_hybrid_art_ndk")
    add_subdirectory(../../tests/m18_bionic_libcpp_pthread "${CMAKE_BINARY_DIR}/tests/m18_bionic_libcpp_pthread")
    add_subdirectory(../../tests/m18_vlc_framework_compat "${CMAKE_BINARY_DIR}/tests/m18_vlc_framework_compat")
    add_subdirectory(../../tests/m19_vlc_main_libvlc "${CMAKE_BINARY_DIR}/tests/m19_vlc_main_libvlc")
    add_subdirectory(../../tests/m20_wechat_compat "${CMAKE_BINARY_DIR}/tests/m20_wechat_compat")
    add_subdirectory(../../tests/m21_media_codec "${CMAKE_BINARY_DIR}/tests/m21_media_codec")
    add_subdirectory(../../tests/m21_net_bridge "${CMAKE_BINARY_DIR}/tests/m21_net_bridge")
    if(NOT EMSCRIPTEN)
        add_subdirectory(../../tests/m21_douyin_compat "${CMAKE_BINARY_DIR}/tests/m21_douyin_compat")
    endif()
endif()
