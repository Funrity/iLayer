# iLayer native runtime.
#
# This file is used directly by the Android Gradle build (see app/build.gradle.kts)
# and, via the top-level CMakeLists.txt, for host-side builds of the tests.
cmake_minimum_required(VERSION 3.22.1)

project(ilayer_native VERSION 0.9.30 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

option(ILAYER_HOST_JNI "Also build the JNI library on a non-Android host (needs a JDK)" OFF)

# Warnings are applied per target so that future third-party code is unaffected.
function(ilayer_enable_warnings target)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor)
endfunction()

# ---------------------------------------------------------------------------
# ilayer_core: platform-independent runtime code (no JNI, no UI). Future
# modules (runtime/loader, runtime/linker, runtime/objc, runtime/frameworks)
# become their own libraries that ilayer_runtime links against; they are added
# when they contain real code.
# ---------------------------------------------------------------------------
add_library(ilayer_core STATIC
    runtime.cpp
    logger.cpp
)
target_include_directories(ilayer_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(ilayer_core PUBLIC ILAYER_VERSION="${PROJECT_VERSION}")
set_target_properties(ilayer_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
ilayer_enable_warnings(ilayer_core)

# ---------------------------------------------------------------------------
# ilayer_analysis: Stage 1 file analysis (IPA / IPSW / DMG / APFS / Mach-O
# headers). Pure C++ on top of zlib and Apple's LZFSE decoder; no JNI.
# ---------------------------------------------------------------------------
if(ANDROID)
    set(ILAYER_ZLIB z)   # provided by the NDK sysroot
else()
    find_package(ZLIB REQUIRED)
    set(ILAYER_ZLIB ZLIB::ZLIB)
endif()

add_library(ilayer_lzfse STATIC
    third_party/lzfse/lzfse_decode.c
    third_party/lzfse/lzfse_decode_base.c
    third_party/lzfse/lzfse_fse.c
    third_party/lzfse/lzvn_decode_base.c
    third_party/lzfse/lzvn_decode_buffer.c
)
set_target_properties(ilayer_lzfse PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_compile_options(ilayer_lzfse PRIVATE -w)   # vendored code: not subject to our warning policy

add_library(ilayer_analysis STATIC
    analysis/bytes.cpp
    analysis/zip.cpp
    analysis/plist.cpp
    analysis/macho_peek.cpp
    analysis/macho_detail.cpp
    analysis/dmg.cpp
    analysis/apfs.cpp
    analysis/classify.cpp
    analysis/report.cpp
    analysis/analyzer.cpp
    analysis/ipa_analyzer.cpp
    analysis/ipsw_analyzer.cpp
    analysis/session.cpp
)

# ---------------------------------------------------------------------------
# ilayer_loader: Stage 3 Mach-O loader, libSystem shim and guest runner.
# ---------------------------------------------------------------------------
add_library(ilayer_loader STATIC
    loader/loader.cpp
    loader/pac_patch.cpp
    loader/libsystem_shim.cpp
    loader/vfs.cpp
    loader/threads.cpp
    loader/net.cpp
    loader/cxx_shim.cpp
    loader/images.cpp
    loader/runner.cpp
    loader/run_archive.cpp
    objc/objc_runtime.cpp
    objc/foundation.cpp
    objc/foundation_extra.cpp
    objc/foundation_more.cpp
    ui/uikit.cpp
    ui/nib.cpp
    ui/png.cpp
    ui/car.cpp
    loader/selftest.cpp
)
target_link_libraries(ilayer_loader PUBLIC ilayer_analysis)

target_include_directories(ilayer_analysis PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/analysis)
target_link_libraries(ilayer_analysis PUBLIC ilayer_core ilayer_lzfse ${ILAYER_ZLIB})
set_target_properties(ilayer_analysis PROPERTIES POSITION_INDEPENDENT_CODE ON)
ilayer_enable_warnings(ilayer_analysis)

set_target_properties(ilayer_loader PROPERTIES POSITION_INDEPENDENT_CODE ON)
ilayer_enable_warnings(ilayer_loader)

# ---------------------------------------------------------------------------
# ilayer_runtime: the shared library loaded by System.loadLibrary().
# ---------------------------------------------------------------------------
if(ANDROID OR ILAYER_HOST_JNI)
    add_library(ilayer_runtime SHARED jni_bridge.cpp)
    target_link_libraries(ilayer_runtime PRIVATE ilayer_loader ilayer_analysis ilayer_core ilayer_lzfse ${ILAYER_ZLIB})
    ilayer_enable_warnings(ilayer_runtime)

    if(ANDROID)
        find_library(ILAYER_LOG_LIB log REQUIRED)
        target_link_libraries(ilayer_runtime PRIVATE ${ILAYER_LOG_LIB})
        # 16 KB page-size compatibility (Android 15+) and early detection of
        # unresolved symbols at link time instead of at load time.
        target_link_options(ilayer_runtime PRIVATE
            -Wl,-z,max-page-size=16384
            -Wl,-z,defs)
    else()
        find_package(JNI REQUIRED)
        target_include_directories(ilayer_runtime PRIVATE ${JNI_INCLUDE_DIRS})
    endif()
endif()
