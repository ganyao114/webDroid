include_guard(GLOBAL)

include("${CMAKE_CURRENT_LIST_DIR}/Aosp17CoreJni.cmake")
option(AOSP17_ART_INTERP_HGRAPH "Enable ART HGraph promotion for the DEX interpreter" ON)
if(AOSP17_ART_INTERP_HGRAPH)
    include("${CMAKE_CURRENT_LIST_DIR}/Aosp17ArtHGraph.cmake")
else()
    include("${CMAKE_CURRENT_LIST_DIR}/Aosp17Art.cmake")
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(_interp "${CMAKE_CURRENT_LIST_DIR}/../runtime/aosp17_shims/art_interp")
set(_framework_jni "${AOSP17_SOURCE_DIR}/frameworks/base/core/jni")
set(_thunk_dir "${CMAKE_CURRENT_BINARY_DIR}/aosp17-interp/jni")

# Keep the AOSP definitions and their registration tables in the core JNI target.
# The generated translation units add a typed callable for each registered pointer.
get_target_property(_core_jni_sources aosp17_core_jni SOURCES)
set(_jni_wrappers)
foreach(source android_content_res_ApkAssets android_util_XmlBlock android_util_StringBlock
               android_util_AssetManager)
    set(original "${_framework_jni}/${source}.cpp")
    set(wrapper "${_thunk_dir}/${source}.cpp")
    add_custom_command(OUTPUT "${wrapper}"
        COMMAND "${Python3_EXECUTABLE}" "${_interp}/generate_jni.py"
            --source "${original}" --wrapper "${wrapper}"
        DEPENDS "${original}" "${_interp}/generate_jni.py"
        VERBATIM)
    list(REMOVE_ITEM _core_jni_sources "${original}")
    list(APPEND _core_jni_sources "${wrapper}")
    list(APPEND _jni_wrappers "${wrapper}")
endforeach()
add_custom_target(aosp17_interp_jni_thunks DEPENDS ${_jni_wrappers})
add_dependencies(aosp17_core_jni aosp17_interp_jni_thunks)
set_property(TARGET aosp17_core_jni PROPERTY SOURCES "${_core_jni_sources}")
target_include_directories(aosp17_core_jni PRIVATE "${_interp}")

_wa_art_static(aosp17_art_interp "${_interp}"
    class_linker.cpp gc_heap.cpp interpreter.cpp runtime.cpp boot.cpp boot_collections.cpp
    boot_platform.cpp boot_files.cpp certificates.cpp deflater.cpp jni.cpp tier1.cpp vm_runtime.cpp dex_wasm_cache.cpp)
if(EMSCRIPTEN)
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(wa_libunibreak
        URL https://github.com/adah1972/libunibreak/releases/download/libunibreak_8_0_1/libunibreak-8.0.1.tar.gz
        URL_HASH SHA256=ac0dcc96c395bc86ff7f86f6b91d8b45bc8c39db775f3f1e73f947a11520737b)
    FetchContent_MakeAvailable(wa_libunibreak)
    set(_linebreak "${wa_libunibreak_SOURCE_DIR}/src")
    add_library(wa_unicode_linebreak STATIC "${_linebreak}/linebreak.c" "${_linebreak}/linebreakdata.c"
        "${_linebreak}/linebreakdef.c" "${_linebreak}/eastasianwidthdef.c" "${_linebreak}/unibreakdef.c")
    target_include_directories(wa_unicode_linebreak PUBLIC "${_linebreak}")
    target_link_libraries(aosp17_art_interp PRIVATE wa_unicode_linebreak)

    target_sources(aosp17_art_interp PRIVATE "${_interp}/dex_wasm_jit.cpp")
    target_link_options(aosp17_art_interp INTERFACE -sALLOW_TABLE_GROWTH=1)
    # Generated method bodies contain native layout offsets and helper indices.
    # Invalidate the persisted ABI when the interpreter or toolchain changes.
    file(GLOB _java_jit_inputs CONFIGURE_DEPENDS "${_interp}/*.cpp" "${_interp}/*.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_java_jit_inputs})
    set(_java_jit_abi "${CMAKE_CXX_COMPILER_VERSION};${CMAKE_BUILD_TYPE};${AOSP17_ART_INTERP_HGRAPH}")
    foreach(_input IN LISTS _java_jit_inputs)
        file(SHA256 "${_input}" _digest)
        string(APPEND _java_jit_abi ";${_digest}")
    endforeach()
    string(SHA256 _java_jit_abi "${_java_jit_abi}")
    set_source_files_properties("${_interp}/dex_wasm_jit.cpp" PROPERTIES
        COMPILE_DEFINITIONS "WA_DEX_WASM_CACHE_ABI=\"${_java_jit_abi}\"")
endif()
target_include_directories(aosp17_art_interp PUBLIC "${_interp}"
    PRIVATE "${AOSP17_SOURCE_DIR}/art/runtime" "${CMAKE_CURRENT_LIST_DIR}/../include")
target_link_libraries(aosp17_art_interp PUBLIC aosp17_libdexfile aosp17_libartbase wa_libkern
    PRIVATE aosp17_core_jni aosp17_zlib)
include("${CMAKE_CURRENT_LIST_DIR}/Aosp17Certificates.cmake")
if(AOSP17_ART_INTERP_HGRAPH)
    get_target_property(_hgraph_includes aosp17_art_hgraph INTERFACE_SYSTEM_INCLUDE_DIRECTORIES)
    target_include_directories(aosp17_art_interp SYSTEM BEFORE PRIVATE ${_hgraph_includes})
    target_compile_definitions(aosp17_art_interp PRIVATE WA_INTERP_HGRAPH=1)
    target_link_libraries(aosp17_art_interp PRIVATE aosp17_art_hgraph)
endif()
