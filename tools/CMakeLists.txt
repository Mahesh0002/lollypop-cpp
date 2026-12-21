# Tools

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(LIBCURL REQUIRED IMPORTED_TARGET libcurl)

add_executable(fetch_lyrics fetch_lyrics.cpp)

target_include_directories(fetch_lyrics PRIVATE
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/backend/include
    ${CMAKE_SOURCE_DIR}/storage/include
    ${CMAKE_SOURCE_DIR}/third_party
)

target_link_libraries(fetch_lyrics PRIVATE
    lollypop-storage
    lollypop-backend
    ${SQLITE3_LIBRARIES}
    ${GLIB_LIBRARIES}
    ${GIO_LIBRARIES}
    PkgConfig::LIBCURL
    Threads::Threads
)

# Cloud publisher: standalone CLI (decoupled from the desktop runtime).
pkg_check_modules(CLOUD_PUBLISHER_DEPS QUIET IMPORTED_TARGET
    sqlite3 glib-2.0 taglib libcurl)
if(CLOUD_PUBLISHER_DEPS_FOUND)
    add_subdirectory(cloud-publisher)
endif()

# stream_probe is standalone prototype tooling; do not hard-require GStreamer
# dev packages for the main build.
pkg_check_modules(GSTREAMER_STREAM_PROBE QUIET IMPORTED_TARGET
    gstreamer-1.0 gstreamer-audio-1.0 gstreamer-pbutils-1.0)
if(GSTREAMER_STREAM_PROBE_FOUND)
    add_subdirectory(stream_probe)
endif()
