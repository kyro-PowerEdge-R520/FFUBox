add_library(ffubox_core SHARED
    src/logger.cpp
    src/tier_detect.cpp
    src/guest_arena.cpp
    src/thunk_registry.cpp
    src/cpu_dynarmic.cpp
)

set_target_properties(ffubox_core PROPERTIES
    OUTPUT_NAME "ffubox_core"
    CXX_VISIBILITY_PRESET default
)

target_include_directories(ffubox_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

if(FFUBOX_HAS_DYNARMIC)
    target_link_libraries(ffubox_core PRIVATE dynarmic)
    target_compile_definitions(ffubox_core PUBLIC FFUBOX_ENABLE_DYNARMIC=1)
endif()

if(ANDROID)
    target_link_libraries(ffubox_core
        PRIVATE
            log
            android
            vulkan
            aaudio
            mediandk
            camera2ndk
    )
endif()
