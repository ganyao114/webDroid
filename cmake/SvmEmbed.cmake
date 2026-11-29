include_guard(GLOBAL)

if(NOT DEFINED SVM_SOURCE_DIR)
    if(IS_DIRECTORY "${CMAKE_SOURCE_DIR}/build-host/swiftvm-dev")
        set(SVM_SOURCE_DIR "${CMAKE_SOURCE_DIR}/build-host/swiftvm-dev")
    else()
        include(FetchContent)
        # Populate SwiftVM for the portable targets declared below.
        FetchContent_Declare(wa_swiftvm
            GIT_REPOSITORY https://github.com/ganyao114/SwiftVM.git
            GIT_TAG f1b50bb160d0ca7b8264c9d0186606509c2d4c1e
            GIT_SUBMODULES_RECURSE TRUE
            SOURCE_SUBDIR source/runtime)
        FetchContent_MakeAvailable(wa_swiftvm)
        set(SVM_SOURCE_DIR "${wa_swiftvm_SOURCE_DIR}")
    endif()
endif()

# Import the source lists for SwiftVM's portable targets.
function(_wa_embed_swiftvm)
    set(source "${SVM_SOURCE_DIR}/source")
    set(externals "${source}/runtime/externals")
    set(binary "${CMAKE_CURRENT_BINARY_DIR}/swiftvm")
    set(declarations "")
    foreach(file IN ITEMS CMakeLists.txt cmake/ArmNumeric.cmake
                          source/runtime/platform/wasm/compiler.cmake)
        file(READ "${SVM_SOURCE_DIR}/${file}" contents)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SVM_SOURCE_DIR}/${file}")
        string(APPEND declarations "\n${contents}")
    endforeach()

    set(targets svm_base svm_ir svm_ir_optimize svm_vixl_exact svm_arm64_numeric svm_aarch64_decode
                svm_arm32_numeric svm_ir_direct svm_arm32_ir svm_arm64_ir svm_wasm)
    foreach(target IN LISTS targets)
        string(REGEX MATCH "add_library\\(${target} STATIC[^)]+\\)" declaration "${declarations}")
        string(REGEX MATCHALL "source/[A-Za-z0-9_./-]+\\.(cpp|cc)" sources "${declaration}")
        if(NOT sources)
            message(FATAL_ERROR "SwiftVM portable source list missing for ${target}")
        endif()
        list(TRANSFORM sources PREPEND "${SVM_SOURCE_DIR}/")
        add_library(${target} STATIC ${sources})
    endforeach()
    add_library(svm_system_query STATIC "${source}/runtime/platform/system_query.cpp")
    list(APPEND targets svm_system_query)

    if(NOT TARGET fmt::fmt)
        if(EXISTS "${externals}/fmt/CMakeLists.txt")
            set(FMT_DOC OFF)
            set(FMT_TEST OFF)
            set(FMT_INSTALL OFF)
            set(FMT_OS OFF)
            set(FMT_SYSTEM_HEADERS ON)
            add_subdirectory("${externals}/fmt" "${binary}/fmt" EXCLUDE_FROM_ALL)
            list(APPEND targets fmt)
            if(EMSCRIPTEN)
                # Bundled fmt 9 predates Clang's current consteval checks.
                target_compile_definitions(fmt PUBLIC FMT_CONSTEVAL=)
            endif()
        else()
            find_package(fmt CONFIG REQUIRED)
        endif()
    endif()
    if(NOT TARGET svm_softfloat_ext80)
        add_subdirectory("${externals}/SoftFloat-3e" "${binary}/softfloat" EXCLUDE_FROM_ALL)
        list(APPEND targets svm_softfloat_ext80)
    endif()

    foreach(target IN LISTS targets)
        if(target MATCHES "^svm_" AND NOT target STREQUAL "svm_softfloat_ext80")
            target_include_directories(${target} SYSTEM PUBLIC "${source}")
            target_compile_features(${target} PUBLIC cxx_std_20)
        endif()
        if(EMSCRIPTEN)
            target_compile_options(${target} PRIVATE -O3 -msimd128 -matomics -mbulk-memory
                $<$<COMPILE_LANGUAGE:CXX>:-fwasm-exceptions>)
            target_link_options(${target} INTERFACE -msimd128 -matomics -mbulk-memory -fwasm-exceptions)
        endif()
    endforeach()

    target_link_libraries(svm_base PUBLIC fmt::fmt)
    target_link_libraries(svm_ir_optimize PUBLIC svm_ir)
    target_include_directories(svm_vixl_exact SYSTEM PUBLIC "${externals}/vixl")
    target_compile_definitions(svm_vixl_exact PUBLIC VIXL_INCLUDE_TARGET_AARCH64)
    target_link_libraries(svm_arm64_numeric PRIVATE svm_softfloat_ext80 svm_vixl_exact)
    target_compile_definitions(svm_arm64_numeric PRIVATE LITTLEENDIAN=1 SOFTFLOAT_FAST_INT64=1
        SOFTFLOAT_BUILTIN_CLZ=1 FEXCORE_PRESERVE_ALL_ATTR= FEXCORE_HAS_PRESERVE_ALL_ATTR=0)
    target_link_libraries(svm_arm32_numeric PUBLIC svm_arm64_numeric)
    target_link_libraries(svm_aarch64_decode PUBLIC svm_vixl_exact)

    target_compile_definitions(svm_ir_direct PRIVATE SVM_EMBEDDED_ARM32=1)
    target_sources(svm_ir_direct PRIVATE "${source}/runtime/arch/x86/vector_crypto.cpp")
    target_include_directories(svm_ir_direct PRIVATE "${source}/runtime/arch/x86")
    target_link_libraries(svm_ir_direct PUBLIC svm_ir PRIVATE svm_arm64_numeric)
    target_link_libraries(svm_arm32_ir PUBLIC svm_ir PRIVATE svm_ir_direct svm_arm32_numeric)
    target_sources(svm_arm64_ir PRIVATE "${source}/runtime/frontend/arm64/interpreter.cpp")
    target_link_libraries(svm_arm64_ir PUBLIC svm_ir
        PRIVATE svm_aarch64_decode svm_ir_direct svm_arm64_numeric svm_system_query)
    target_link_libraries(svm_wasm PUBLIC svm_ir)
endfunction()

_wa_embed_swiftvm()
