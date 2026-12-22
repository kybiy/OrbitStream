# Developer / diagnostic tools (not required by the host/client executables).

orbit_add_executable(OrbitHwInfo
    SOURCES hwinfo/main.cpp
    DEPS orbit_diagnostics)

orbit_add_executable(OrbitEncodeBench
    SOURCES encode_bench/main.cpp
    DEPS orbit_host_pipeline orbit_diagnostics)

orbit_add_executable(OrbitTestPattern WIN32
    SOURCES test_pattern/main.cpp
    DEPS orbit_core orbit_platform d2d1 dwrite)
set_target_properties(OrbitTestPattern PROPERTIES LINK_FLAGS "/ENTRY:wmainCRTStartup")

orbit_add_executable(OrbitAudioProbe
    SOURCES audio_probe/main.cpp
    DEPS orbit_audio)

orbit_add_executable(OrbitSampleGame WIN32
    SOURCES sample_game/main.cpp
    DEPS orbit_core orbit_platform d2d1 dwrite ole32)
set_target_properties(OrbitSampleGame PROPERTIES LINK_FLAGS "/ENTRY:wmainCRTStartup")
