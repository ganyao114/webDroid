set(fixture "${CMAKE_CURRENT_SOURCE_DIR}/fixture")
set(package "${CMAKE_CURRENT_BINARY_DIR}/package")
set(classes "${CMAKE_CURRENT_BINARY_DIR}/classes")
set(jar "${CMAKE_CURRENT_BINARY_DIR}/media.jar")
set(dex "${package}/classes.dex")

add_custom_command(OUTPUT "${dex}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${classes}" "${package}"
    COMMAND "${WA_JAVAC_EXECUTABLE}" --release 8 -encoding UTF-8 -classpath "${WA_ANDROID_JAR}"
        -d "${classes}" "${fixture}/MediaActivity.java"
    COMMAND "${WA_JAR_EXECUTABLE}" cf "${jar}" -C "${classes}" .
    COMMAND "${WA_D8_EXECUTABLE}" --release --min-api 28 --lib "${WA_ANDROID_JAR}"
        --output "${package}" "${jar}"
    DEPENDS "${fixture}/MediaActivity.java" "${WA_ANDROID_JAR}"
    VERBATIM)

set(manifest "${CMAKE_CURRENT_BINARY_DIR}/manifest.apk")
add_custom_command(OUTPUT "${manifest}"
    COMMAND "${WA_AAPT2_EXECUTABLE}" link -I "${WA_ANDROID_JAR}"
        --manifest "${fixture}/AndroidManifest.xml" --min-sdk-version 28 --target-sdk-version 36
        -A "${fixture}/assets" -o "${manifest}"
    DEPENDS "${fixture}/AndroidManifest.xml" "${fixture}/assets/avc.clip" "${fixture}/assets/hevc.clip"
    VERBATIM)
set(signing "${PROJECT_SOURCE_DIR}/tools/aosp/launcher3_build/signing")
set(key "${signing}/offline-test.pk8")
set(cert "${signing}/offline-test.x509.pem")

foreach(abi arm64-v8a armeabi-v7a)
    if(abi STREQUAL "arm64-v8a")
        set(driver aarch64-linux-android28-clang)
    else()
        set(driver armv7a-linux-androideabi28-clang)
    endif()
    find_program(media_clang_${abi} "${driver}" HINTS "${WA_ANDROID_NDK_BIN}"
        NO_CMAKE_FIND_ROOT_PATH REQUIRED)
    set(lib "lib/${abi}/libm21_codec.so")
    add_custom_command(OUTPUT "${package}/${lib}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${package}/lib/${abi}"
        COMMAND "${media_clang_${abi}}" -O2 -shared -fPIC -Wall -Wextra -Wl,--no-undefined
            -Wl,-soname,libm21_codec.so "${fixture}/codec.c" -lmediandk -landroid -o "${package}/${lib}"
        DEPENDS "${fixture}/codec.c" "${media_clang_${abi}}"
        VERBATIM)
    set(apk "${CMAKE_CURRENT_BINARY_DIR}/media-${abi}.apk")
    set(unsigned "${CMAKE_CURRENT_BINARY_DIR}/media-${abi}-unsigned.apk")
    add_custom_command(OUTPUT "${apk}"
        COMMAND "${CMAKE_COMMAND}" -E copy "${manifest}" "${unsigned}"
        COMMAND "${CMAKE_COMMAND}" -E chdir "${package}" "${WA_ZIP_EXECUTABLE}" -q -0
            "${unsigned}" classes.dex "${lib}"
        COMMAND "${WA_APKSIGNER_EXECUTABLE}" sign --key "${key}" --cert "${cert}"
            --v1-signing-enabled false --v2-signing-enabled true --v3-signing-enabled false
            --v4-signing-enabled false --out "${apk}" "${unsigned}"
        DEPENDS "${manifest}" "${dex}" "${package}/${lib}" "${key}" "${cert}"
        VERBATIM)
    set(apk_${abi} "${apk}")
endforeach()

add_custom_target(wa_media_codec_apks ALL DEPENDS "${apk_arm64-v8a}" "${apk_armeabi-v7a}")
get_target_property(fallback aosp17_framework_core WA_FRAMEWORK_DEX)
set(inputs "${WA_LAUNCHER_FRAMEWORK_DEX}" "${fallback}" "${WA_LAUNCHER_FRAMEWORK_RES}"
    "${apk_arm64-v8a}" "${apk_armeabi-v7a}")

if(EMSCRIPTEN)
    add_test(NAME test_m21_pcm_audio_output_node COMMAND "${WA_NODE_EXECUTABLE}" --test
        "${CMAKE_CURRENT_SOURCE_DIR}/test_pcm_audio_output.mjs")
    add_test(NAME test_m21_media_codec_node COMMAND "${WA_NODE_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_media_codec.mjs" "$<TARGET_FILE:android_system>" ${inputs})
    set_tests_properties(test_m21_media_codec_node PROPERTIES TIMEOUT 180)
else()
    add_executable(test_m21_media_codec test_media_codec.cpp)
    target_compile_features(test_m21_media_codec PRIVATE cxx_std_23)
    target_include_directories(test_m21_media_codec PRIVATE ../../runtime/android_system ../m17_hybrid_art_ndk)
    target_link_libraries(test_m21_media_codec PRIVATE wa_android_system wa_android_system_foreground aosp17_art_interp)
    add_dependencies(test_m21_media_codec wa_media_codec_apks wa_foreground_framework_assets)
    add_test(NAME test_m21_media_codec COMMAND test_m21_media_codec ${inputs})
    set_tests_properties(test_m21_media_codec PROPERTIES TIMEOUT 120)
endif()
