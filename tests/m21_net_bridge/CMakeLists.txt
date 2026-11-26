find_program(WA_NODE_EXECUTABLE node HINTS /opt/homebrew/bin NO_CMAKE_FIND_ROOT_PATH REQUIRED)

add_executable(test_m21_lazy_dex test_lazy_dex.cpp)
target_compile_features(test_m21_lazy_dex PRIVATE cxx_std_23)
target_link_libraries(test_m21_lazy_dex PRIVATE aosp17_art_interp)

set(commercial_apks "${CMAKE_SOURCE_DIR}/third_party/commercial_apks")
set(dex_cases weixin8080_arm64 douyin_arm64)
get_target_property(tls_framework aosp17_upstream_framework WA_FRAMEWORK_DEX)
get_target_property(tls_fallback aosp17_framework_core WA_FRAMEWORK_DEX)
add_executable(test_m21_tls_trust test_tls_trust.cpp)
target_compile_features(test_m21_tls_trust PRIVATE cxx_std_23)
target_link_libraries(test_m21_tls_trust PRIVATE aosp17_art_interp wa_linker_ffi ssl)
add_dependencies(test_m21_tls_trust aosp17_framework_core)
if(EMSCRIPTEN)
    set_target_properties(test_m21_tls_trust PROPERTIES SUFFIX ".mjs")
    target_link_libraries(test_m21_tls_trust PRIVATE svm_wasm)
    target_compile_definitions(test_m21_tls_trust PRIVATE
        WA_TLS_FRAMEWORK="/framework.jar" WA_TLS_FALLBACK="/fallback.dex" WA_TLS_FIXTURE="/localhost.pem")
    target_link_options(test_m21_tls_trust PRIVATE
        -pthread -fwasm-exceptions -flto=thin -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=node
        -sINVOKE_RUN=0 -sFORCE_FILESYSTEM=1 -sINITIAL_MEMORY=134217728 -sSTACK_SIZE=2097152
        -sEXPORTED_RUNTIME_METHODS=FS,callMain,HEAPU8)
    add_test(NAME test_m21_tls_trust_wasm COMMAND "${WA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/run_tls_trust_wasm.mjs" "$<TARGET_FILE:test_m21_tls_trust>"
        "${tls_framework}" "${tls_fallback}")
    set_tests_properties(test_m21_tls_trust_wasm PROPERTIES TIMEOUT 45)
    set_target_properties(test_m21_lazy_dex PROPERTIES SUFFIX ".mjs")
    target_link_options(test_m21_lazy_dex PRIVATE
        --no-entry -pthread -fwasm-exceptions -flto=thin -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=web,worker,node
        -sSHARED_MEMORY=1 -sINITIAL_MEMORY=268435456 -sSTACK_SIZE=1048576 -sABORTING_MALLOC=0
        -sEXPORTED_FUNCTIONS=_malloc,_free -sEXPORTED_RUNTIME_METHODS=FS,HEAPU8,mmapAlloc)
    foreach(apk IN LISTS dex_cases)
        add_test(NAME test_m21_lazy_dex_wasm_${apk} COMMAND "${WA_NODE_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_lazy_dex.mjs"
            "$<TARGET_FILE:test_m21_lazy_dex>" "${commercial_apks}/${apk}.apk")
        set_tests_properties(test_m21_lazy_dex_wasm_${apk} PROPERTIES
            SKIP_REGULAR_EXPRESSION "APK is absent" TIMEOUT 180)
    endforeach()

    set(driver "${WA_ANDROID_NDK_BIN}/aarch64-linux-android24-clang")
    if(NOT EXISTS "${driver}")
        file(GLOB drivers "${WA_ANDROID_SDK}/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android24-clang")
        list(SORT drivers COMPARE NATURAL ORDER DESCENDING)
        list(GET drivers 0 driver)
    endif()
    set(guest "${CMAKE_CURRENT_BINARY_DIR}/libwa_m21_net.so")
    add_custom_command(OUTPUT "${guest}"
        COMMAND "${driver}" -std=c11 -O2 -fno-builtin -fPIC -shared -Wl,--no-undefined
            -Wl,-soname,libwa_m21_net.so "${CMAKE_CURRENT_SOURCE_DIR}/guest_net.c" -landroid -o "${guest}"
        DEPENDS guest_net.c VERBATIM)
    add_custom_target(wa_m21_net_guest DEPENDS "${guest}")
    add_executable(test_m21_net_bridge test_net_bridge.cpp)
    add_dependencies(test_m21_net_bridge wa_m21_net_guest)
    set_target_properties(test_m21_net_bridge PROPERTIES SUFFIX ".mjs")
    target_link_libraries(test_m21_net_bridge PRIVATE wa_linker_ffi svm_wasm)
    target_link_options(test_m21_net_bridge PRIVATE
        --no-entry -pthread -fwasm-exceptions -flto=thin -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=web,worker,node
        -sSHARED_MEMORY=1 -sINITIAL_MEMORY=67108864 -sSTACK_SIZE=1048576
        -sEXPORTED_FUNCTIONS=_malloc,_free -sEXPORTED_RUNTIME_METHODS=HEAPU8)
    foreach(engine IN ITEMS node chrome)
        add_test(NAME test_m21_net_bridge_${engine} COMMAND "${WA_NODE_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/run_net_bridge.mjs" "${engine}"
            "$<TARGET_FILE:test_m21_net_bridge>" "${guest}")
        set_tests_properties(test_m21_net_bridge_${engine} PROPERTIES
            SKIP_REGULAR_EXPRESSION "Chrome is absent" TIMEOUT 120)
    endforeach()
else()
    target_compile_definitions(test_m21_tls_trust PRIVATE
        WA_TLS_FRAMEWORK="${tls_framework}"
        WA_TLS_FALLBACK="${tls_fallback}"
        WA_TLS_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/localhost-cert.pem"
        WA_TLS_FIXTURE_KEY="${CMAKE_CURRENT_SOURCE_DIR}/localhost-key.pem")
    add_test(NAME test_m21_tls_trust COMMAND test_m21_tls_trust)
    set_tests_properties(test_m21_tls_trust PROPERTIES TIMEOUT 30)
    foreach(apk IN LISTS dex_cases)
        add_test(NAME test_m21_lazy_dex_${apk} COMMAND test_m21_lazy_dex "${commercial_apks}/${apk}.apk")
        set_tests_properties(test_m21_lazy_dex_${apk} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endforeach()
    add_test(NAME test_m21_net_proxy COMMAND "${WA_NODE_EXECUTABLE}" --test
        "${CMAKE_CURRENT_SOURCE_DIR}/test_net_proxy.mjs")
    set_tests_properties(test_m21_net_proxy PROPERTIES TIMEOUT 30)
endif()
