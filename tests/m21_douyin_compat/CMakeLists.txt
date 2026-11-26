get_target_property(douyin_framework aosp17_upstream_framework WA_FRAMEWORK_DEX)
get_target_property(douyin_fallback aosp17_framework_core WA_FRAMEWORK_DEX)
get_target_property(douyin_resources aosp17_upstream_framework WA_FRAMEWORK_RES)

add_executable(test_m21_douyin_compat test_douyin_boot.cpp)
set_target_properties(test_m21_douyin_compat PROPERTIES OUTPUT_NAME test_douyin_boot)
target_compile_features(test_m21_douyin_compat PRIVATE cxx_std_23)
target_compile_definitions(test_m21_douyin_compat PRIVATE
    WA_DOUYIN_FRAMEWORK="${douyin_framework}"
    WA_DOUYIN_FALLBACK="${douyin_fallback}"
    WA_DOUYIN_RESOURCES="${douyin_resources}"
    WA_DOUYIN_APK="${CMAKE_SOURCE_DIR}/third_party/commercial_apks/douyin_arm64.apk")
target_include_directories(test_m21_douyin_compat PRIVATE
    ../../runtime/android_system ../m17_hybrid_art_ndk)
target_link_libraries(test_m21_douyin_compat PRIVATE
    wa_android_system wa_android_system_foreground aosp17_art_interp)
add_dependencies(test_m21_douyin_compat wa_foreground_framework_assets)

add_test(NAME test_m21_douyin_compat COMMAND test_m21_douyin_compat)
set_tests_properties(test_m21_douyin_compat PROPERTIES
    SKIP_REGULAR_EXPRESSION "Douyin APK is absent" TIMEOUT 720)
