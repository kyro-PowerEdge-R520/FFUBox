add_library(ffubox_ce7 SHARED
    src/ce7_kernel.cpp
)

set_target_properties(ffubox_ce7 PROPERTIES
    OUTPUT_NAME "ffubox_ce7"
    CXX_VISIBILITY_PRESET default
)

target_include_directories(ffubox_ce7
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ffubox_ce7
    PUBLIC
        ffubox_core
)
