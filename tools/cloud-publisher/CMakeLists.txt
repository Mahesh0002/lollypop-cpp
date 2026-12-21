# Cloud publisher - standalone CLI tool for publishing a local music library
# to the Hugging Face Storage Bucket (S3-compatible).
#
# Intentionally decoupled from the desktop application runtime: it links only
# sqlite3, TagLib, glib and libcurl, never GTK/GStreamer. Run it manually to
# scan a local music folder, build a catalogue SQLite snapshot, write a manifest
# and (when credentials are configured) upload new/changed FLAC objects.
#
# Usage: cloud-publisher --music-dir ~/.Music --state-dir ~/.local/share/lollypop-cpp/cloud-publisher \
#                        --catalogue-dir <output> --manifest-dir <output> [--dry-run]

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET gobject-2.0)
pkg_check_modules(TAGLIB REQUIRED IMPORTED_TARGET taglib)
pkg_check_modules(LIBCURL REQUIRED IMPORTED_TARGET libcurl)

add_executable(cloud-publisher
    publisher.cpp
    catalogue_builder.cpp
)

target_include_directories(cloud-publisher PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/third_party
)

target_link_libraries(cloud-publisher PRIVATE
    PkgConfig::SQLITE3
    PkgConfig::GLIB
    PkgConfig::TAGLIB
    PkgConfig::LIBCURL
    Threads::Threads
)

target_compile_features(cloud-publisher PRIVATE cxx_std_20)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(cloud-publisher PRIVATE
        -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor
        -Wold-style-cast -Wcast-align -Wunused -Wconversion -Wsign-conversion
        -Wnull-dereference -Wdouble-promotion -Wformat=2
    )
endif()
