# Module libraries. Each module is a static library with explicit dependencies,
# so capture / encoder / network / decoder can be tested in isolation.

orbit_add_library(orbit_core
    SOURCES core/Result.cpp core/Log.cpp core/Config.cpp core/Json.cpp core/CommandLine.cpp core/Locale.cpp)

orbit_add_library(orbit_platform
    SOURCES platform/Win32.cpp platform/ProcessMetrics.cpp platform/D3D11.cpp platform/ImageWic.cpp platform/HardwareInfo.cpp
            platform/WindowTheme.cpp
    DEPS orbit_core ole32 shell32 psapi d3d11 dxgi dxguid windowscodecs dwmapi)

orbit_add_library(orbit_capture
    SOURCES capture/DesktopDuplicator.cpp capture/WindowCapture.cpp
    DEPS orbit_platform d3dcompiler windowsapp)

orbit_add_library(orbit_encoder
    SOURCES encoder/NvencEncoder.cpp
    DEPS orbit_platform)
target_include_directories(orbit_encoder PRIVATE "${FFNVCODEC_INCLUDE_DIR}")

orbit_add_library(orbit_diagnostics
    SOURCES diagnostics/HardwareInfo.cpp diagnostics/GpuUsage.cpp
    DEPS orbit_encoder mfplat mfuuid pdh dxguid)

orbit_add_library(orbit_host_pipeline
    SOURCES host/CaptureEncodePipeline.cpp host/CaptureHealth.cpp
    DEPS orbit_capture orbit_encoder)

orbit_add_library(orbit_decoder
    SOURCES decoder/MfH264Decoder.cpp
    DEPS orbit_platform mfplat mfuuid wmcodecdspuuid)

# R4 design system: tokens, Direct2D canvas, immediate-mode widgets, MSAA accessibility.
orbit_add_library(orbit_ui
    SOURCES ui/Theme.cpp ui/Canvas.cpp ui/Ui.cpp ui/Accessibility.cpp ui/UiTrace.cpp
    DEPS orbit_core d2d1 dwrite oleacc)

orbit_add_library(orbit_renderer
    SOURCES renderer/D3D11Renderer.cpp
    DEPS orbit_platform d2d1 dwrite)

orbit_add_library(orbit_security
    SOURCES security/Crypto.cpp security/Handshake.cpp security/Tls.cpp security/PairedDevices.cpp security/SecretStore.cpp
        security/TrustedHosts.cpp
    DEPS orbit_core bcrypt secur32 crypt32 ncrypt)

orbit_add_library(orbit_library
    SOURCES library/GameLibrary.cpp
    DEPS orbit_platform orbit_security)

orbit_add_library(orbit_network
    SOURCES network/Protocol.cpp network/Socket.cpp network/Handshake.cpp network/AdaptiveBitrate.cpp network/UdpTransport.cpp network/StunClient.cpp network/UdpHolePuncher.cpp network/ReliableUdpChannel.cpp network/UdpMux.cpp network/DirectP2p.cpp network/RendezvousClient.cpp network/DirectController.cpp
    DEPS orbit_security ws2_32 iphlpapi winhttp)

orbit_add_library(orbit_update
    SOURCES update/AutoUpdater.cpp
    DEPS orbit_platform bcrypt winhttp)
target_compile_definitions(orbit_update PRIVATE ORBIT_UPDATE_FEED="${ORBIT_UPDATE_FEED}")

orbit_add_library(orbit_host_server
    SOURCES host/StreamServer.cpp host/ConsentPrompt.cpp host/GameLauncher.cpp host/GameProcessModel.cpp host/SteamLocator.cpp
            host/LanAddresses.cpp host/DisplayManager.cpp host/LocalInputPriority.cpp host/EmergencyLock.cpp
    DEPS orbit_network orbit_platform orbit_library orbit_input comctl32 dwmapi advapi32 iphlpapi winhttp)

orbit_add_library(orbit_input
    SOURCES input/InputInjector.cpp input/VirtualGamepad.cpp input/GamepadReader.cpp
    DEPS orbit_network orbit_platform)  # R6.0: XInput and ViGEmClient are loaded at run time (no import libraries)

# ---- executables -------------------------------------------------------------

orbit_add_library(orbit_host_ui
    SOURCES host/HostShell.cpp
    DEPS orbit_client_ui orbit_host_server)

orbit_add_executable(OrbitStreamHost GUI
    ICON orbitstream_host.ico
    DESCRIPTION "OrbitStream Host - Game-Only Remote Play"
    SOURCES host/main.cpp host/HostWindow.cpp host/GameSessionCoordinator.cpp
    DEPS orbit_host_ui orbit_renderer orbit_host_pipeline orbit_host_server orbit_diagnostics orbit_library orbit_input orbit_audio comdlg32)

orbit_add_library(orbit_client_ui
    SOURCES client/ClientSettings.cpp client/ClientShell.cpp client/ConnectionError.cpp update/UpdatePanel.cpp
    DEPS orbit_ui orbit_update orbit_network orbit_platform orbit_security)

orbit_add_executable(OrbitStreamClient GUI
    ICON orbitstream_client.ico
    DESCRIPTION "OrbitStream Client - Game-Only Remote Play"
    SOURCES client/main.cpp
    DEPS orbit_client_ui orbit_network orbit_decoder orbit_renderer orbit_diagnostics orbit_audio orbit_input comctl32)

orbit_add_library(orbit_audio
    SOURCES audio/WasapiLoopback.cpp audio/ProcessLoopback.cpp audio/OpusCodec.cpp audio/AudioPlayback.cpp audio/HostAudioControl.cpp
    DEPS orbit_platform ole32 mmdevapi Opus::opus)
