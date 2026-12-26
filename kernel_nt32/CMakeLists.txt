add_library(ffubox_nt32 SHARED
    src/apiset.cpp
    src/ssn_extractor.cpp
    src/pe_loader.cpp
    src/hle_thunk.cpp
    src/coreui_hle.cpp
    src/d3d11_hle.cpp
    src/win32k.cpp
    src/nt_kernel.cpp
)

set_target_properties(ffubox_nt32 PROPERTIES
    OUTPUT_NAME "ffubox_nt32"
    CXX_VISIBILITY_PRESET default
)

target_include_directories(ffubox_nt32
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ffubox_nt32
    PUBLIC
        ffubox_core
)
