find_package(GTest CONFIG REQUIRED)
include(GoogleTest)

# Hardware-independent tests: safe on any Windows machine / CI. Includes
# loopback-socket integration tests of the server, handshake and protocol.
orbit_add_executable(orbit_unit_tests
    SOURCES
        unit/test_main.cpp
        unit/BoundedQueueTests.cpp
        unit/ConfigTests.cpp
        unit/ProtocolTests.cpp
        unit/SecurityTests.cpp
        unit/MiscTests.cpp
        unit/ServerIntegrationTests.cpp
        unit/InputPolicyTests.cpp
        unit/GameLibraryTests.cpp
        unit/TlsTests.cpp
        unit/AudioTests.cpp
        unit/GameProcessTests.cpp
        unit/LocaleAndArtworkTests.cpp
        unit/R4Tests.cpp
        unit/R42Tests.cpp
        unit/R43Tests.cpp
        unit/R431IntegrationTests.cpp
        unit/R432Tests.cpp
        unit/R51Tests.cpp
        unit/R52Tests.cpp
        unit/R53AudioTests.cpp
        unit/R53TransportTests.cpp
        unit/R54Stage1Tests.cpp
        unit/R54Stage2Tests.cpp
        unit/R541Stage1Tests.cpp
        unit/R541Stage2Tests.cpp
        unit/R542Tests.cpp
        unit/R543Tests.cpp
        unit/R544TeardownTests.cpp
        unit/R60Tests.cpp
        unit/R70ResilienceTests.cpp
        unit/R70UiOverlayTests.cpp
        unit/R70CodecTests.cpp
        unit/R81Stage1Tests.cpp
        unit/R81Transport120Tests.cpp
        unit/R81P2pPolishTests.cpp
        unit/R81Client120Tests.cpp
        unit/R80NatTests.cpp
        unit/R80DirectTransportTests.cpp
        unit/R80UiTests.cpp
        unit/R90HostMuteTests.cpp
        unit/R90UpdaterTests.cpp
        unit/R90UiTests.cpp
        unit/R91InputPriorityTests.cpp
        unit/R91EmergencyLockTests.cpp
        unit/R91UiTests.cpp
        ../src/host/GameSessionCoordinator.cpp
    DEPS orbit_core orbit_platform orbit_network orbit_security orbit_library orbit_host_server orbit_host_pipeline orbit_input orbit_audio orbit_client_ui orbit_renderer orbit_host_ui GTest::gtest)
gtest_discover_tests(orbit_unit_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit")

# Tests that need an NVIDIA GPU (NVENC), hardware H.264 decoding and an
# interactive desktop session. Run with: ctest --preset x64-release-gpu
orbit_add_executable(orbit_gpu_tests
    SOURCES gpu/test_main.cpp gpu/GpuTests.cpp gpu/GpuCadenceTests.cpp gpu/GpuCodecTests.cpp gpu/Gpu120FpsTests.cpp
        gpu/GpuGameSessionTests.cpp ../src/host/GameSessionCoordinator.cpp
    DEPS orbit_capture orbit_encoder orbit_decoder orbit_diagnostics orbit_host_pipeline orbit_host_server orbit_library orbit_input
         orbit_audio orbit_network orbit_security GTest::gtest psapi)
add_dependencies(orbit_gpu_tests OrbitSampleGame)
gtest_discover_tests(orbit_gpu_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "gpu" RUN_SERIAL TRUE)
