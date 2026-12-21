# APP-1 streaming prototype (standalone, not linked into production).
find_package(PkgConfig REQUIRED)
pkg_check_modules(GSTREAMER_STREAM_PROBE REQUIRED IMPORTED_TARGET
    gstreamer-1.0 gstreamer-audio-1.0 gstreamer-pbutils-1.0)

add_executable(stream_probe stream_probe.cpp)
target_link_libraries(stream_probe PRIVATE PkgConfig::GSTREAMER_STREAM_PROBE)
target_compile_features(stream_probe PRIVATE cxx_std_20)
