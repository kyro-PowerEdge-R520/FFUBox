cmake_minimum_required(VERSION 3.22)

project(FFUBox
    VERSION 0.1.0
    DESCRIPTION "Native user-mode Windows Phone / W10M runtime for unrooted Android"
    LANGUAGES C CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# ---------------------------------------------------------------------------
# Build Options
# ---------------------------------------------------------------------------
option(FFUBOX_BUILD_PREP  "Build the ffubox-prep firmware ingestion CLI" ON)
option(FFUBOX_BUILD_TESTS "Build automated Phase 0/1 verification tests" ON)
option(FFUBOX_BUILD_CE7   "Build the libffubox_ce7.so personality" ON)

set(_default_dynarmic OFF)
if((ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a") OR EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dynarmic/CMakeLists.txt")
    set(_default_dynarmic ON)
endif()
option(FFUBOX_ENABLE_DYNARMIC "Enable Dynarmic ARM32/Thumb-2 -> AArch64 user-mode JIT" ${_default_dynarmic})
option(FFUBOX_FETCH_DYNARMIC  "Fetch Dynarmic via FetchContent if not vendored in third_party/" OFF)

# ---------------------------------------------------------------------------
# Target Platform & ABI Detection
# ---------------------------------------------------------------------------
if(ANDROID)
    message(STATUS "FFUBox target: Android (${ANDROID_ABI}, API ${ANDROID_PLATFORM})")
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        set(FFUBOX_HOST_ARCH "arm64")
        add_compile_definitions(FFUBOX_HOST_ARM64=1)
    elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
        set(FFUBOX_HOST_ARCH "arm32")
        add_compile_definitions(FFUBOX_HOST_ARM32=1 FFUBOX_TIER1_NATIVE_AARCH32_BUILD=1)
    else()
        set(FFUBOX_HOST_ARCH "${ANDROID_ABI}")
    endif()
    add_compile_definitions(FFUBOX_ANDROID=1)
else()
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _proc)
    if(_proc MATCHES "arm64|aarch64")
        set(FFUBOX_HOST_ARCH "arm64")
        add_compile_definitions(FFUBOX_HOST_ARM64=1)
    elseif(_proc MATCHES "x86_64|amd64")
        set(FFUBOX_HOST_ARCH "x86_64")
        add_compile_definitions(FFUBOX_HOST_X86_64=1)
    else()
        set(FFUBOX_HOST_ARCH "${_proc}")
    endif()
    message(STATUS "FFUBox target: Host ${CMAKE_SYSTEM_NAME} (${FFUBOX_HOST_ARCH})")
endif()

# Strict warnings
if(MSVC)
    add_compile_options(/W4 /permissive-)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter)
endif()

# ---------------------------------------------------------------------------
# Dynarmic Integration (Tier 2: CPU-only ARM32/Thumb-2 -> AArch64/x64 JIT)
# ---------------------------------------------------------------------------
if(FFUBOX_ENABLE_DYNARMIC)
    set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_FRONTENDS "A32" CACHE STRING "" FORCE)
    set(DYNARMIC_ENABLE_NO_EXECUTE_SUPPORT OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
    set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
    set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dynarmic/CMakeLists.txt")
        message(STATUS "Using vendored Dynarmic from third_party/dynarmic")
        if(ANDROID)
            # Dynarmic only needs Boost headers (Boost::boost). Under Android NDK
            # cross-compilation, CMake restricts find_package to the NDK sysroot,
            # so locate host header-only Boost explicitly and avoid linking host libs.
            if(NOT Boost_INCLUDE_DIR)
                foreach(_boost_candidate /opt/homebrew/include /usr/local/include /usr/include)
                    if(EXISTS "${_boost_candidate}/boost/version.hpp")
                        set(Boost_INCLUDE_DIR "${_boost_candidate}" CACHE PATH "Path to Boost headers for Dynarmic" FORCE)
                        break()
                    endif()
                endforeach()
            endif()
            if(Boost_INCLUDE_DIR)
                set(_ffubox_saved_include_mode "${CMAKE_FIND_ROOT_PATH_MODE_INCLUDE}")
                set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
                set(Boost_NO_BOOST_CMAKE ON)
                set(Boost_USE_STATIC_LIBS ON)
                if(NOT TARGET Boost::boost)
                    add_library(Boost::boost INTERFACE IMPORTED)
                    target_include_directories(Boost::boost INTERFACE "${Boost_INCLUDE_DIR}")
                endif()
                message(STATUS "Android cross-compile: using header-only Boost from ${Boost_INCLUDE_DIR}")
            endif()
        endif()
        add_subdirectory(third_party/dynarmic EXCLUDE_FROM_ALL)
        if(ANDROID AND TARGET fmt)
            # NDK r30+ libc++ removes transitive <cstdlib> under _LIBCPP_REMOVE_TRANSITIVE_INCLUDES,
            # which bundled {fmt} 11.1.4 defines before calling malloc/free in fmt/format.h.
            target_compile_options(fmt PUBLIC -include stdlib.h)
        endif()
        if(ANDROID AND DEFINED _ffubox_saved_include_mode)
            set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE "${_ffubox_saved_include_mode}")
            unset(_ffubox_saved_include_mode)
        endif()
        set(FFUBOX_HAS_DYNARMIC TRUE)
    elseif(FFUBOX_FETCH_DYNARMIC)
        include(FetchContent)
        FetchContent_Declare(
            dynarmic
            GIT_REPOSITORY https://github.com/azahar-emu/dynarmic.git
            GIT_TAG        master
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(dynarmic)
        set(FFUBOX_HAS_DYNARMIC TRUE)
    else()
        message(WARNING "FFUBOX_ENABLE_DYNARMIC=ON, but third_party/dynarmic not found and FFUBOX_FETCH_DYNARMIC=OFF. Building with Thumb2BringupCpu fallback.")
        set(FFUBOX_HAS_DYNARMIC FALSE)
    endif()
else()
    set(FFUBOX_HAS_DYNARMIC FALSE)
endif()

if(FFUBOX_HAS_DYNARMIC)
    add_compile_definitions(FFUBOX_ENABLE_DYNARMIC=1)
endif()

# ---------------------------------------------------------------------------
# FFUBox Modules
# ---------------------------------------------------------------------------
add_subdirectory(core)
add_subdirectory(kernel_nt32)

if(FFUBOX_BUILD_CE7)
    add_subdirectory(kernel_ce7)
endif()

if(FFUBOX_BUILD_PREP)
    add_subdirectory(tools/ffubox-prep)
endif()

if(ANDROID AND FFUBOX_BUILD_PREP)
    add_library(ffubox_jni SHARED
        core/src/jni_bridge.cpp
    )
    set_target_properties(ffubox_jni PROPERTIES
        OUTPUT_NAME "ffubox_jni"
        CXX_VISIBILITY_PRESET default
    )
    target_link_libraries(ffubox_jni PRIVATE
        ffubox_prep_lib
        ffubox_nt32
        ffubox_core
        log
        android
    )
endif()

if(FFUBOX_BUILD_TESTS)
    enable_testing()
    add_executable(test_phase0_phase1 tests/test_phase0_phase1.cpp)
    target_link_libraries(test_phase0_phase1 PRIVATE
        ffubox_nt32
        ffubox_core
        ffubox_prep_lib
    )
    add_test(NAME Phase0AndPhase1Verification COMMAND test_phase0_phase1)

    add_executable(test_real_ntdll tests/test_real_ntdll.cpp)
    target_link_libraries(test_real_ntdll PRIVATE
        ffubox_nt32
        ffubox_core
        ffubox_prep_lib
    )

    add_executable(test_w10m_shell tests/test_w10m_shell.cpp)
    target_link_libraries(test_w10m_shell PRIVATE
        ffubox_nt32
        ffubox_core
        ffubox_prep_lib
    )
endif()
