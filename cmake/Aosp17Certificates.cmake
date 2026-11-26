include_guard(GLOBAL)

include(FetchContent)
find_package(Git REQUIRED)
FetchContent_Declare(wa_boringssl
    DOWNLOAD_COMMAND "${GIT_EXECUTABLE}" init -q <SOURCE_DIR>
    COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> fetch --no-tags --depth=1
        https://android.googlesource.com/platform/external/boringssl 0cd1f6a94b670e6b61af95a06e71e690ae8e3262
    COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> checkout --detach FETCH_HEAD
    SOURCE_SUBDIR wa-unused)
FetchContent_MakeAvailable(wa_boringssl)

function(_wa_add_certificate_crypto)
    set(BUILD_TESTING OFF)
    set(BUILD_SHARED_LIBS OFF)
    if(EMSCRIPTEN)
        set(OPENSSL_NO_ASM ON)
    endif()
    add_subdirectory("${wa_boringssl_SOURCE_DIR}/src" "${wa_boringssl_BINARY_DIR}" EXCLUDE_FROM_ALL)
endfunction()
_wa_add_certificate_crypto()

set(_wa_ca_generator "${CMAKE_CURRENT_LIST_DIR}/../tools/aosp/build_system_ca_header.py")
set(_wa_ca_header "${_thunk_dir}/system_ca_certificates.inc")
add_custom_command(OUTPUT "${_wa_ca_header}"
    COMMAND "${Python3_EXECUTABLE}" "${_wa_ca_generator}" "${_wa_ca_header}"
    DEPENDS "${_wa_ca_generator}"
    COMMENT "Staging the Android 17 system CA certificates"
    VERBATIM)
target_sources(aosp17_art_interp PRIVATE "${_wa_ca_header}")
target_include_directories(aosp17_art_interp PRIVATE "${_thunk_dir}")
target_link_libraries(aosp17_art_interp PRIVATE ssl crypto)
