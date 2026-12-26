add_library(ffubox_prep_lib STATIC
    src/ffu_parser.cpp
    src/fs_extract.cpp
    src/regf_reader.cpp
    src/profile_manifest.cpp
)

target_include_directories(ffubox_prep_lib
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(ffubox_prep_lib
    PUBLIC
        ffubox_nt32
        ffubox_core
)

add_executable(ffubox-prep
    src/main.cpp
)

target_link_libraries(ffubox-prep
    PRIVATE
        ffubox_prep_lib
)
