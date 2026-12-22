// R4 Host control window: the orbit_ui HostShell drawn with Direct2D, rendered on demand on the
// window thread (input, 1 Hz live statistics while visible, scheduled animation steps). Nothing
// is drawn while the window is minimized; hosting itself keeps running in its own threads.
#include "host/HostWindow.h"

#include <winsock2.h>
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "client/ClientSettings.h"
#include "client/ClientShell.h"
#include "ui/UiTrace.h"
#include "core/Clock.h"
#include "core/Version.h"
#include "core/Locale.h"
#include "core/Log.h"
#include "diagnostics/GpuUsage.h"
#include "encoder/NvencEncoder.h"
#include "host/ConsentPrompt.h"
#include "host/EmergencyLock.h"
#include "host/GameSessionCoordinator.h"
#include "host/HostShell.h"
#include "host/LanAddresses.h"
#include "host/SteamLocator.h"
#include "host/StreamServer.h"
#include "library/GameLibrary.h"
#include "orbit/Version.h"
#include "platform/D3D11.h"
#include "platform/ImageWic.h"
#include "platform/ProcessMetrics.h"
#include "platform/Win32.h"
#include "platform/WindowTheme.h"
#include "renderer/D3D11Renderer.h"
#include "security/Invitation.h"
#include "security/PairedDevices.h"
#include "security/Tls.h"
#include "ui/Accessibility.h"
#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Ui.h"

namespace orbit::host {
namespace {

using client::L;

constexpr UINT_PTR kTimerStats = 1;
constexpr UINT_PTR kTimerAnim = 2;

std::wstring W(std::string_view s) { return platform::Utf8ToWide(s); }

std::wstring BrowseFile(HWND owner, const wchar_t* filter, const wchar_t* title) {
    wchar_t path[1024]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = path;
    ofn.nMaxFile = static_cast<DWORD>(std::size(path));
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (::GetOpenFileNameW(&ofn)) return path;
    return {};
}

std::wstring BrowseFolder(HWND owner, const wchar_t* title) {
    platform::ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(title);
    if (FAILED(dlg->Show(owner))) return {};
    platform::ComPtr<IShellItem> item;
    if (FAILED(dlg->GetResult(&item))) return {};
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
        out = p;
        ::CoTaskMemFree(p);
    }
    return out;
}

std::optional<std::filesystem::path> AppFile(const wchar_t* name) {
    auto dir = platform::AppDataDirectory();
    if (!dir) return std::nullopt;
    return *dir / name;
}

// ---- host settings persistence (host_settings.conf, key = value) ---------------------------

std::string SerializeHostSettings(const HostConfig& c, const std::string& invitationAddress) {
    static constexpr const char* kMatchModes[] = {"preserve-host", "match-client", "automatic"};
    static constexpr const char* kPrioModes[] = {"manual-only", "suspend-on-local", "lock-on-local"};
    static constexpr const char* kHotkeys[] = {"ctrl+alt+f12", "ctrl+alt+f11", "ctrl+shift+f12"};
    const char* modeStr = kMatchModes[std::clamp<int>(c.displayMatchMode, 0, 2)];
    const char* prioStr = kPrioModes[std::clamp<int>(c.localInputPriorityMode, 0, 2)];
    const char* hkStr = kHotkeys[std::clamp<int>(c.emergencyLockShortcut, 0, 2)];
    return std::format(
        "# OrbitStream Host settings (written by the Host window)\n"
        "width = {}\nheight = {}\nfps = {}\nbitrate = {}\ncursor = {}\ndisplay = {}\nport = {}\n"
        "consent_prompt = {}\npairing_code_minutes = {}\nallow_lan = {}\ninvitation_address = {}\n"
        "allow_display_switch = {}\ndisplay_match_mode = {}\nauto_restore_display = {}\n"
        "max_client_width = {}\nmax_client_height = {}\nmax_client_fps = {}\nmax_client_bitrate = {}\n"
        "display_grace_seconds = {}\nlocal_input_priority = {}\nemergency_lock_shortcut = {}\nrendezvous_url = {}\nrendezvous_room = {}\n"
        "mute_host_audio = {}\nupdate_feed_url = {}\nupdate_check_on_start = {}\nlocal_mouse_priority = {}\nlocal_mouse_cooldown_ms = {}\n",
        c.video.width, c.video.height, c.video.fps, c.video.bitrateKbps, c.video.captureCursor ? "true" : "false", c.displayIndex,
        c.port, c.requireConsentPrompt ? "true" : "false", c.pairingCodeMinutes, c.allowLan ? "true" : "false", invitationAddress,
        c.allowRemoteDisplaySwitch ? "true" : "false", modeStr, c.autoRestoreDisplay ? "true" : "false",
        c.maxClientWidth, c.maxClientHeight, c.maxClientFps, c.maxClientBitrateKbps, c.displayReconnectGraceSeconds,
        prioStr, hkStr, c.rendezvousUrl, c.rendezvousRoom, c.muteHostAudio, c.updateFeed, c.updateCheckOnStart,
        c.localMousePriority, c.localMouseCooldownMs);
}

}  // namespace

namespace {
int g_startPage = 0;
}
void SetHostStartPage(int page) { g_startPage = std::clamp(page, 0, 3); }

void ApplySavedHostSettings(HostConfig& config, std::string* invitationAddress) {
    auto path = AppFile(L"host_settings.conf");
    if (!path) return;
    std::error_code ec;
    if (!std::filesystem::exists(*path, ec)) return;
    auto kv = LoadKeyValueFile(*path);
    if (!kv) return;
    HostConfig next = config;
    for (const auto& [k, v] : *kv) {
        if (k == "allow_lan") {
            next.allowLan = v == "true";
            if (next.allowLan) next.useTls = true;
        } else if (k == "invitation_address") {
            if (invitationAddress) {
                if (auto n = ParseUInt(v, 0, 64)) *invitationAddress = "#" + std::to_string(*n);  // R4/R4.1: a list index
                else if (IsDottedIPv4(v)) *invitationAddress = std::string(v);                       // R4.2: the address itself
            }
        } else {
            (void)ApplyHostSetting(next, k, v);  // invalid values keep the defaults
        }
    }
    if (next.allowLan && next.bindAddress == "127.0.0.1") next.bindAddress = "0.0.0.0";
    if (next.Validate()) config = next;
}

namespace {

class HostWindowState {
public:
    HostWindowState(HostConfig cfg, security::SessionCode code, std::filesystem::path gamesPath)
        : config_(std::move(cfg)),
          code_(std::move(code)),
          gamesPath_(std::move(gamesPath)),
          library_(std::make_shared<library::GameLibrary>()),
          pairedDevices_(std::make_shared<security::PairedDevices>()),
          shell_(appearance_, config_),
          ui_(canvas_) {
        config_.allowRemoteInput = false;  // remote input is always off until allowed in this session
        (void)library_->Load(gamesPath_);
        if (auto p = security::PairedDevices::DefaultPath()) (void)pairedDevices_->Load(*p);
        if (auto certPath = security::TlsIdentity::DefaultHostCertPath()) {
            if (auto id = security::TlsIdentity::LoadOrCreatePersistent(*certPath)) tlsIdentity_ = *id;
        }
        ApplySavedHostSettings(config_, &selectedIp_);
        displayManager_ = std::make_shared<DisplayManager>(
            CreateWin32DisplayBackend(), AppFile(L"display_recovery.conf").value_or(std::filesystem::path{}));
        {
            wchar_t exe[1024]{};
            ::GetModuleFileNameW(nullptr, exe, 1024);
            updater_ = std::make_unique<update::AutoUpdater>(std::string(kBuildLabel), AppFile(L"updates").value_or(std::filesystem::path{}), exe);
            updater_->onChange = [this] { if (const HWND h = hwnd_) ::InvalidateRect(h, nullptr, FALSE); };
            updater_->SetFeed(config_.updateFeed);
            updater_->TakeLastResult();
            if (const auto v = updater_->View(); !v.lastResult.empty()) shell_.ShowToast(update::StatusText(v), !v.lastResult.starts_with("ok"), NowUs());
            if (config_.updateCheckOnStart && updater_->View().configured) updater_->Check();
        }
        hostAudio_ = std::make_shared<audio::HostAudioControl>(audio::CreateWin32EndpointMute(), AppFile(L"audio_restore.txt").value_or(std::filesystem::path{}));
        if (hostAudio_->RecoverAfterCrash()) {
            shell_.ShowToast(L(L"The PC sound left muted by an interrupted session was restored.",
                               L"O som deste PC, deixado mudo por uma sessão interrompida, foi restaurado."), false, NowUs());
        }
        if (auto rec = displayManager_->LoadUnresolvedRecovery()) {
            ORBIT_LOG_WARN("display", "detected unresolved display recovery record for {} (original {}x{}@{}Hz); "
                                      "use 'Restore original resolution' in Settings if needed",
                           platform::WideToUtf8(rec->deviceName), rec->originalMode.width, rec->originalMode.height,
                           rec->originalMode.refreshHz);
            shell_.ShowToast(L(L"A previous session left a display recovery record. Use 'Restore original resolution' in Settings if needed.",
                               L"Uma sessão anterior deixou um registro de recuperação de vídeo. Use 'Restaurar resolução original' nas Configurações se necessário."),
                             true, NowUs());
        }
        shell_.Navigate(static_cast<HostPage>(g_startPage));
        if (auto p = AppFile(L"host_ui.conf")) {
            std::error_code ec;
            if (std::filesystem::exists(*p, ec)) appearance_ = client::LoadClientSettings(*p);
            else appearance_.accent = 0;  // Host default accent: blue (the Client uses teal)
        }
        if (!appearance_.language && config_.language) appearance_.language = config_.language;
        SetCurrentLanguage(appearance_.language.value_or(DetectSystemLanguage()));
        lan_ = EnumerateLanAddresses();
        SyncSelectedAddress();
        for (const auto& o : platform::EnumerateOutputs()) {
            const auto& r = o.desc.DesktopCoordinates;
            DisplayView d;
            d.name = std::format(L"{} {}", L(L"Display", L"Monitor"), o.globalIndex + 1);
            d.width = static_cast<std::uint32_t>(r.right - r.left);
            d.height = static_cast<std::uint32_t>(r.bottom - r.top);
            displays_.push_back(d);
            if (o.globalIndex == config_.displayIndex) gpuName_ = W(platform::AdapterName(o.adapter.Get()));
        }
    }

    ~HostWindowState() {
        // R5.4.4 exit safety net: the R5.4.3 field hang blocked the session control loop, and this destructor
        // waited on it forever (Windows "AppHangB1"). If stopping ever blocks again, record it and end the process
        // after 30 s. The log line is written on its own thread so a blocked logger cannot stop the exit.
        const HANDLE stopped = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread exitGuard([stopped] {
            if (!stopped || ::WaitForSingleObject(stopped, 30'000) != WAIT_TIMEOUT) return;
            std::thread([] {
                ORBIT_LOG_ERROR("host", "exit blocked for 30 s while stopping the session; terminating the host process");
            }).detach();
            ::Sleep(300);
            ::TerminateProcess(::GetCurrentProcess(), 0x52344);
        });
        StopHosting();
        if (stopped) ::SetEvent(stopped);
        exitGuard.join();
        if (stopped) ::CloseHandle(stopped);
        covers_.clear();
        renderer_.reset();
    }

    bool Init(HWND hwnd) {
        hwnd_ = hwnd;
        dpi_ = ::GetDpiForWindow(hwnd);
        bool warp = false;
        auto d3d = platform::CreateClientD3D11Device(&warp);
        if (!d3d) {
            ORBIT_LOG_ERROR("host", "host window: no Direct3D 11 device: {}", d3d.error().Describe());
            return false;
        }
        auto r = renderer::D3D11Renderer::Create(hwnd, *d3d);
        if (!r) {
            ORBIT_LOG_ERROR("host", "host window renderer: {}", r.error().Describe());
            return false;
        }
        renderer_ = std::move(*r);
        a11y_ = std::make_unique<ui::AccessibleTree>(hwnd);
        a11y_->onActivate = [this](std::uint64_t id) {
            ui::InputEvent e;
            e.type = ui::InputEvent::Type::Activate;
            e.target = id;
            PushEvent(e);
        };
        a11y_->onFocus = [this](std::uint64_t id) {
            ui::InputEvent e;
            e.type = ui::InputEvent::Type::Focus;
            e.target = id;
            PushEvent(e);
        };
        ui_.getClipboard = [this] { return ReadClipboard(); };
        ui_.setClipboard = [this](std::wstring_view t) { WriteClipboard(t); };
        (void)platform::ApplyNativeWindowTheme(hwnd_, appearance_.theme == client::ThemeChoice::Dark);
        lock_.Attach(CreateWin32HotkeyRegistrar(hwnd_), config_.emergencyLockShortcut);  // before any session, until the window closes
        UpdateLocalPriorityRawInput();
        InstallTrayIcon();
        ::SetTimer(hwnd_, kTimerStats, 1000, nullptr);
        UpdateTitle();
        return true;
    }

    static constexpr UINT kWmTrayIcon = WM_APP + 10;
    void UpdateLocalPriorityRawInput() {
        if (!hwnd_) return;
        if (rawSinkRegistered_) return;
        RAWINPUTDEVICE rids[2]{};
        rids[0].usUsagePage = 0x01;
        rids[0].usUsage = 0x06;  // keyboard
        rids[0].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        rids[0].hwndTarget = hwnd_;
        rids[1].usUsagePage = 0x01;
        rids[1].usUsage = 0x02;  // mouse
        rids[1].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
        rids[1].hwndTarget = hwnd_;
        if (::RegisterRawInputDevices(rids, 2, sizeof(RAWINPUTDEVICE))) {
            rawSinkRegistered_ = true;
        }
    }

    void InstallTrayIcon() {
        if (!hwnd_ || trayAdded_) return;
        NOTIFYICONDATAW nid{sizeof(nid)};
        nid.hWnd = hwnd_;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = kWmTrayIcon;
        nid.hIcon = static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                    ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        if (!nid.hIcon) nid.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
        wcsncpy_s(nid.szTip, L"OrbitStream Host", _TRUNCATE);
        trayAdded_ = ::Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    }

    void CleanupWindowHooks() {
        if (rawSinkRegistered_) {
            RAWINPUTDEVICE devices[]{{1, 6, RIDEV_REMOVE, nullptr}, {1, 2, RIDEV_REMOVE, nullptr}};
            ::RegisterRawInputDevices(devices, 2, sizeof(RAWINPUTDEVICE));
            rawSinkRegistered_ = false;
        }
        lock_.Detach();
        if (hwnd_ && trayAdded_) {
            NOTIFYICONDATAW nid{sizeof(nid)};
            nid.hWnd = hwnd_;
            nid.uID = 1;
            ::Shell_NotifyIconW(NIM_DELETE, &nid);
            trayAdded_ = false;
        }
    }

    void OnLockChanged(bool locked) {
        if (coordinator_) coordinator_->SetHostInputLocked(locked);
        shell_.ShowToast(locked ? L(L"Remote input locked by Host (video and audio continue).",
                                    L"Controle remoto bloqueado pelo Host (vídeo e áudio continuam).")
                                : L(L"Remote input unlocked by Host.",
                                    L"Controle remoto liberado pelo Host."),
                         false, NowUs());
        Invalidate();
    }

    bool OnHotkey(int id) { return lock_.OnHotkey(id); }
    bool OnEmergencyKeyDown(UINT vk, bool repeat) {
        return lock_.OnKeyDown(vk, ::GetKeyState(VK_CONTROL) < 0, ::GetKeyState(VK_SHIFT) < 0, ::GetKeyState(VK_MENU) < 0, repeat);
    }

    void ObserveDeviceButton(HANDLE device, UINT vk, bool down) {
        auto key = std::make_pair(device, vk);
        if (down) {
            if (!deviceButtons_.insert(key).second) return;
        } else {
            deviceButtons_.erase(key);
            if (std::ranges::any_of(deviceButtons_, [vk](const auto& entry) { return entry.second == vk; })) return;
        }
        if (coordinator_) coordinator_->ObserveLocalButton(vk, down);
    }

    void OnDeviceRemoved(HANDLE device) {
        auto it = deviceButtons_.lower_bound({device, 0});
        while (it != deviceButtons_.end() && it->first == device) {
            const UINT vk = (it++)->second;
            ObserveDeviceButton(device, vk, false);
        }
    }

    void OnRawInput(LPARAM lp) {
        if (!rawSinkRegistered_) return;
        RAWINPUT ri{};
        UINT size = sizeof(ri);
        if (::GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) ==
            static_cast<UINT>(-1)) {
            return;
        }
        ULONG_PTR extra = 0;
        if (ri.header.dwType == RIM_TYPEKEYBOARD) extra = ri.data.keyboard.ExtraInformation;
        else if (ri.header.dwType == RIM_TYPEMOUSE) extra = ri.data.mouse.ulExtraInformation;
        else return;
        if (!input::IsGenuinePhysicalLocalInput(ri.header.hDevice, extra)) return;
        if (ri.header.dwType == RIM_TYPEKEYBOARD) {
            const auto& k = ri.data.keyboard;
            const bool down = !(k.Flags & RI_KEY_BREAK);
            const UINT vk = ::MapVirtualKeyW(k.MakeCode | ((k.Flags & RI_KEY_E0) ? 0xe000 : 0), MAPVK_VSC_TO_VK_EX);
            if (!vk) return;
            ObserveDeviceButton(ri.header.hDevice, vk, down);
        } else {
            const USHORT flags = ri.data.mouse.usButtonFlags;
            constexpr UINT keys[]{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
            for (unsigned i = 0; i < 5; ++i) {
                if (flags & (1u << (i * 2))) ObserveDeviceButton(ri.header.hDevice, keys[i], true);
                if (flags & (2u << (i * 2))) ObserveDeviceButton(ri.header.hDevice, keys[i], false);
            }
        }
        if (coordinator_ && ri.header.dwType == RIM_TYPEMOUSE) {  // R9.1
            const auto& ms = ri.data.mouse;
            if (coordinator_->OnLocalMouseSample({ri.header.hDevice, ms.ulExtraInformation, ms.usFlags, ms.usButtonFlags, ms.lLastX, ms.lLastY}, NowUs())) Invalidate();
        }
        if (!coordinator_ || !config_.localInputPriorityMode) return;
        coordinator_->NotifyLocalPhysicalActivity(NowUs());
        if (coordinator_->IsHostInputLocked()) lock_.Sync(true);
    }

    void ShowTrayMenu() {
        if (!hwnd_) return;
        HMENU menu = ::CreatePopupMenu();
        if (!menu) return;
        ::AppendMenuW(menu, MF_STRING, 1001,
                      lock_.Locked() ? L(L"Unlock remote input", L"Liberar controle remoto")
                                       : L(L"Lock remote input", L"Bloquear controle remoto"));
        ::AppendMenuW(menu, MF_STRING, 1002, L(L"Emergency stop input", L"Parar entrada (emergência)"));
        ::AppendMenuW(menu, MF_STRING, 1003, L(L"Restore original resolution", L"Restaurar resolução original"));
        ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        ::AppendMenuW(menu, MF_STRING, 1004, L(L"Show OrbitStream Host", L"Mostrar OrbitStream Host"));
        POINT pt{};
        ::GetCursorPos(&pt);
        ::SetForegroundWindow(hwnd_);
        const UINT cmd = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd_, nullptr);
        ::DestroyMenu(menu);
        if (cmd == 1001) {
            lock_.Toggle();
        } else if (cmd == 1002) {
            config_.allowRemoteInput = false;
            if (coordinator_) coordinator_->EmergencyStopInput();
            Invalidate();
        } else if (cmd == 1003 && displayManager_) {
            auto r = displayManager_->Restore(true);
            if (r == RestoreOutcome::NotNeeded) (void)displayManager_->RecoverFromCrashRecord(true);
            Invalidate();
        } else if (cmd == 1004) {
            if (::IsIconic(hwnd_)) ::ShowWindow(hwnd_, SW_RESTORE);
            ::ShowWindow(hwnd_, SW_SHOW);
            ::SetForegroundWindow(hwnd_);
        }
    }

    void PushEvent(const ui::InputEvent& e) {
        events_.push_back(e);
        Invalidate();
    }
    void Invalidate() {
        if (!paintPending_ && hwnd_) {
            paintPending_ = true;
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    float Scale() const { return static_cast<float>(dpi_) / 96.0f; }
    void SetDpi(UINT dpi) { dpi_ = dpi; }
    void SetMinimized(bool m) { minimized_ = m; }

    void OnResize(UINT w, UINT h) {
        if (!renderer_ || w == 0 || h == 0) return;
        if (auto st = renderer_->Resize(w, h); !st) ORBIT_LOG_WARN("host", "resize: {}", st.error().Describe());
        Invalidate();
    }

    void OnTimer(UINT_PTR id) {
        if (id == kTimerStats) {
            if (minimized_) return;  // no sampling or drawing while minimized
            Invalidate();
        } else if (id == kTimerAnim) {
            ::KillTimer(hwnd_, kTimerAnim);
            animTimer_ = false;
            Invalidate();
        }
    }

    void Paint() {
        paintPending_ = false;
        if (!renderer_ || minimized_) {
            events_.clear();
            return;
        }
        // Up to three passes: an action may change what the next frame shows (e.g. open a dialog).
        for (int pass = 0; pass < 3; ++pass) {
            HostModel model = BuildModel();
            HostActions actions;
            const float scale = Scale();
            const ui::Size vp{renderer_->Width() / scale, renderer_->Height() / scale};
            const auto pal = ui::MakePalette(appearance_.theme == client::ThemeChoice::Light ? ui::ThemeMode::Light : ui::ThemeMode::Dark,
                                             static_cast<ui::Accent>(std::clamp(appearance_.accent, 0, 3)));
            const float clear[3] = {pal.bg.r, pal.bg.g, pal.bg.b};
            std::vector<ui::InputEvent> events;
            events.swap(events_);
            auto t = renderer_->Compose(nullptr, 0, 0, 0, clear, 96.0f * scale, [&](ID2D1DeviceContext* dc) {
                canvas_.Begin(dc);
                ui_.BeginFrame({vp, pal, NowUs(), appearance_.reducedMotion}, events);
                shell_.Draw(ui_, model, actions);
                ui_.EndFrame();
                ui::TraceFrame(ui_, scale);
                canvas_.End();
            });
            if (!t) ORBIT_LOG_WARN("host", "present: {}", t.error().Describe());
            a11y_->Publish(ui_.Elements(), scale, ui_.FocusedId());
            if (!HandleActions(actions)) break;
        }
        const int delay = ui_.NextRedrawDelayMs();
        if (delay >= 0 && !animTimer_) {
            animTimer_ = true;
            ::SetTimer(hwnd_, kTimerAnim, static_cast<UINT>(std::max(delay, 10)), nullptr);
        }
    }

    LRESULT GetObject(WPARAM wp, LPARAM lp) { return a11y_ ? a11y_->HandleGetObject(wp, lp) : 0; }

private:
    // ---- model -------------------------------------------------------------------------

    HostModel BuildModel() {
        HostModel m;
        m.config = config_;
        m.lanAddresses = lan_;
        m.fingerprintHex = tlsIdentity_ ? tlsIdentity_->FingerprintHex() : std::string{};
        m.displays = displays_;
        m.update = updater_->View();
        if (m.update.state == update::UpdateState::Available && !updateAnnounced_) {
            updateAnnounced_ = true;
            shell_.ShowToast(update::StatusText(m.update) + L(L" — see Settings", L" — veja Configurações"), false, NowUs());
        }
        if (coordinator_) m.hostMute = coordinator_->HostMute();
        m.gpuName = gpuName_;
        m.inputAllowed = config_.allowRemoteInput;
        if (coordinator_) lock_.Sync(coordinator_->IsHostInputLocked());
        m.inputLockedByHost = lock_.Locked();
        m.hotkeyConflict = lock_.MainConflict();
        m.extraHotkeyConflict = lock_.ExtraConflict();
        if (displayManager_) m.displayDiag = displayManager_->DiagnosticsSnapshot();
        m.codeLifetimeSeconds = static_cast<std::int64_t>(config_.pairingCodeMinutes) * 60;
        m.lastError = std::move(pendingError_);
        pendingError_.clear();
        m.selectedAddress = selectedIp_;
        m.selectedAvailable = selectedAvailable_;
        m.codeGeneration = codeGeneration_;
        // Invitation for the address the user selected (loopback when LAN is off).
        if (tlsIdentity_ && config_.useTls) {
            std::string addr = "127.0.0.1";
            if (config_.allowLan) addr = selectedIp_;
            // No invitation for an address that is not usable right now: it would only time out.
            if (!config_.allowLan || (selectedAvailable_ && !selectedIp_.empty())) {
                m.invitation = security::FormatInvitation({addr, config_.port, tlsIdentity_->FingerprintHex()});
            }
        }
        const std::int64_t now = NowUs();
        if (now - lastSampleUs_ >= 900'000) {
            procSample_ = proc_.Sample();
            if (!gpu_) gpu_.emplace();
            gpuSample_ = gpu_->Sample();
            lastSampleUs_ = now;
        }
        m.cpuPercent = procSample_.cpuPercent;
        m.workingSetMiB = procSample_.workingSetBytes / 1048576.0;
        m.gpuCountersAvailable = gpuSample_.available;
        m.gpuEncodePercent = gpuSample_.videoEncode;
        m.gpu3dPercent = gpuSample_.graphics3D;
        if (running_ && server_) {
            m.code = code_.Display();
            m.codeSecondsLeft = server_->PairingCodeSecondsLeft();
            m.listeningOn = std::format("{}:{}", config_.bindAddress, config_.port);
            m.connections = server_->Connections();
            m.direct = direct_.View();
            const auto s = server_->Stats();
            switch (s.state) {
                case SessionState::Listening: m.phase = ServerPhase::Listening; break;
                case SessionState::Handshaking: m.phase = ServerPhase::Handshaking; break;
                case SessionState::Streaming: m.phase = ServerPhase::Streaming; break;
                default: m.phase = ServerPhase::Listening; break;
            }
            if (m.phase == ServerPhase::Streaming) {
                if (!sessionStartUs_) sessionStartUs_ = now;
                m.sessionSeconds = (now - sessionStartUs_) / 1'000'000;
            } else {
                sessionStartUs_ = 0;
            }
            m.clientName = W(s.clientName);
            m.clientPeer = W(s.peer);
            m.sentFps = s.sentFps;
            m.sentKbps = s.sentKbps;
            m.rttMs = s.rttMs;
            m.framesSent = s.framesSent;
            m.framesDropped = s.framesDroppedQueueFull;
            m.clientFps = s.client.renderedFpsX100 / 100.0;
            m.clientDecodeMs = s.client.decodeUsAvg / 1000.0;
            m.clientDropped = s.client.droppedFrames;
            m.authFailures = s.authFailures;
            if (m.phase == ServerPhase::Streaming) m.tlsProtocolVersion = s.tlsProtocolVersion;
            m.directP2p = s.directP2p;
            m.udpPayloadBudget = s.udpPayloadBudget;
            m.natType = s.natType;
            m.oldestQueuedAgeMs = s.oldestQueuedFrameAgeMs;
            m.lastSendMs = s.lastSendMs;
            m.slowSendCount = s.slowSendCount;
            if (coordinator_) {
                m.gameState = coordinator_->SessionState();
                m.gameTitle = W(coordinator_->ActiveGameTitle());
                m.inputDiag = coordinator_->InputDiagnostics();
                m.localMouseActive = coordinator_->LocalMouseHasPriority();
                m.localMousePauses = coordinator_->LocalMousePauses();
                {
                    const auto gs = coordinator_->GamepadStats();
                    m.gamepadBackendReady = coordinator_->GamepadBackendAvailable();
                    m.gamepadSlots = gs.connectedSlots;
                    m.gamepadReceived = gs.received;
                    m.gamepadInjected = gs.injected;
                    m.gamepadRejected = gs.rejected;
                }
                m.bottleneck = std::string(net::ToString(coordinator_->CurrentBottleneck()));
                if (auto p = coordinator_->PipelineStats()) {
                    m.captureFps = p->captureFps;
                    m.encodedFps = p->encodedFps;
                    m.encodeMs = p->encodeMs.avgMs;
                    m.hostLatencyMs = p->hostLatencyMs.avgMs;
                    m.sourceW = p->sourceWidth;
                    m.sourceH = p->sourceHeight;
                }
            }
            m.streamW = streamCfg_.width;
            m.streamH = streamCfg_.height;
            m.streamFps = streamCfg_.fps;
        }
        BuildLibraryView(m);
        for (const auto& d : pairedDevices_->List()) {
            HostDeviceView v;
            v.id = d.id;
            v.label = W(d.label.empty() ? d.id.substr(0, 8) : d.label);
            v.revoked = d.revoked;
            v.legacy = d.secretBlobB64.empty();
            v.createdUnix = d.createdUnix;
            v.lastSeenUnix = d.lastSeenUnix;
            v.expiresUnix = d.expiresUnix;
            v.connected = m.phase == ServerPhase::Streaming && !d.label.empty() && W(d.label) == m.clientName;
            m.devices.push_back(std::move(v));
        }
        m.steamApps = steamApps_;
        m.steamScanned = steamScanned_;
        m.steamFound = steamFound_;
        return m;
    }

    void BuildLibraryView(HostModel& m) {
        std::vector<library::GameEntry> all;
        {
            std::lock_guard lock(libraryMutex_);
            all = library_->ListAll();
        }
        std::error_code ec;
        for (const auto& g : all) {
            HostGameView v;
            v.id = g.id;
            v.title = W(g.title);
            v.enabled = g.remoteEnabled;
            v.steamAppId = g.steamAppId;
            v.exeMissing = !std::filesystem::exists(g.executablePath, ec);
            v.exeName = std::filesystem::path(g.executablePath).filename().wstring();
            if (!g.artworkPath.empty()) v.cover = Cover(g.id, g.artworkPath);
            m.games.push_back(std::move(v));
        }
        for (auto& a : m.steamApps) {
            a.alreadyAdded = std::any_of(all.begin(), all.end(), [&](const auto& g) { return g.steamAppId == a.appId; });
        }
    }

    ID2D1Bitmap* Cover(const std::string& id, const std::wstring& path) {
        const std::wstring key = W(id) + L"|" + path;
        if (auto it = covers_.find(key); it != covers_.end()) return it->second.Get();
        platform::ComPtr<ID2D1Bitmap> bmp;
        std::ifstream in(path, std::ios::binary);
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!bytes.empty() && bytes.size() <= 16u * 1024 * 1024) bmp = renderer_->LoadImageBitmap(bytes);
        covers_[key] = bmp;  // cache failures too (no retry every frame)
        return bmp.Get();
    }

    // ---- actions --------------------------------------------------------------------------

    // Returns true when the UI should be drawn again right away.
    bool HandleActions(const HostActions& a) {
        bool restartNow = a.restartHosting;
        if (a.refreshAddresses) {
            lan_ = EnumerateLanAddresses();
            SyncSelectedAddress();
        }
        bool again = false;
        if (a.start) {
            StartHosting();
            again = true;
        }
        if (a.stop) {
            StopHosting();
            again = true;
        }
        if (a.disconnect && server_) server_->DisconnectClient();
        if (a.directGenerate && running_ && server_ && tlsIdentity_) {
            if (!config_.rendezvousUrl.empty() && !net::RendezvousClient::ValidRoom(config_.rendezvousRoom)) {
                config_.rendezvousRoom = net::RendezvousClient::NewRoomCode(12);  // R8.1: once per Host, then reused
                if (auto p = AppFile(L"host_settings.conf")) {
                    (void)client::WriteFileAtomically(*p, SerializeHostSettings(config_, selectedIp_));
                }
            }
            StartDirect();
            again = true;
        }
        if (a.directAnswer) direct_.SubmitAnswer(*a.directAnswer);
        if (a.directCancel) {
            direct_.RequestCancel();
            again = true;
        }
        if (a.stopGame && coordinator_) coordinator_->RequestStopGameByHostUser();
        if (a.keyframe && coordinator_) coordinator_->RequestKeyframe();
        if (a.newCode) {
            if (auto nc = security::SessionCode::Generate()) {
                code_ = *nc;
                if (server_) server_->RotatePairingCode(code_);
                ++codeGeneration_;
                ORBIT_LOG_INFO("security", "a new pairing code was created by the host user");
            }
            again = true;
        }
        if (a.allowInput) {
            config_.allowRemoteInput = *a.allowInput;
            if (coordinator_) coordinator_->SetAllowRemoteInput(*a.allowInput);
            again = true;
        }
        if (a.lockInput) {
            lock_.Set(*a.lockInput);
            again = true;
        }
        if (a.focusGameWindow && coordinator_) {
            if (!coordinator_->BringActiveGameToForeground()) {
                shell_.ShowToast(L(L"Could not bring game window to front (click the game on the taskbar).",
                                   L"Não foi possível trazer a janela do jogo para frente (clique no jogo na barra de tarefas)."),
                                 true, NowUs());
            }
            again = true;
        }
        if (a.emergencyStop) {
            config_.allowRemoteInput = false;
            if (coordinator_) coordinator_->EmergencyStopInput();
            again = true;
        }
        if (a.openLogs) {
            if (auto dir = platform::AppDataDirectory()) ::ShellExecuteW(hwnd_, L"open", (*dir / L"logs").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        if (a.browse) {
            OnBrowse(*a.browse, a.coverFor);
            again = true;
        }
        if (a.editGame) {
            std::optional<library::GameEntry> cur;
            {
                std::lock_guard lock(libraryMutex_);
                cur = library_->FindById(*a.editGame);
            }
            if (cur) shell_.OpenEditor(DraftFrom(*cur));
            again = true;
        }
        if (a.saveGame) {
            SaveGame(*a.saveGame);
            again = true;
        }
        if (a.toggleGame) {
            {
                std::lock_guard lock(libraryMutex_);
                if (auto cur = library_->FindById(*a.toggleGame)) (void)library_->SetRemoteEnabled(*a.toggleGame, !cur->remoteEnabled);
            }
            LibraryChanged();
            again = true;
        }
        if (a.removeGame) {
            {
                std::lock_guard lock(libraryMutex_);
                (void)library_->RemoveGame(*a.removeGame);
            }
            LibraryChanged();
            again = true;
        }
        if (a.scanSteam) {
            steamApps_.clear();
            steamFound_ = static_cast<bool>(FindSteamExecutable());
            installedSteam_ = ListInstalledSteamApps();
            for (const auto& app : installedSteam_) steamApps_.push_back({app.manifest.appId, W(app.manifest.name), false});
            steamScanned_ = true;
            again = true;
        }
        if (a.importSteamApp) {
            for (const auto& app : installedSteam_) {
                if (app.manifest.appId != *a.importSteamApp) continue;
                GameDraft d;
                d.title = W(app.manifest.name);
                d.steamAppId = std::to_wstring(app.manifest.appId);
                d.timeoutSec = std::to_wstring(library::kDefaultLaunchTimeoutSec);
                const auto exes = SuggestGameExecutables(app.installPath);
                if (!exes.empty()) d.exe = exes.front().wstring();
                d.workDir.clear();
                d.hint = exes.size() > 1 ? std::format(L"{} {}", exes.size(), L(L"executables found — check that this one is the game",
                                                                                     L"executáveis encontrados — confira se este é o jogo"))
                                         : (exes.empty() ? std::wstring(L(L"No executable found — choose it with Browse",
                                                                          L"Nenhum executável encontrado — escolha em Procurar"))
                                                         : std::wstring(L(L"Steam game detected", L"Jogo Steam detectado")));
                shell_.OpenEditor(std::move(d));
            }
            again = true;
        }
        if (a.revokeDevice) {
            (void)pairedDevices_->SetRevoked(a.revokeDevice->first, a.revokeDevice->second);
            SavePairedDevices();
            again = true;
        }
        if (a.removeDevice) {
            (void)pairedDevices_->Remove(*a.removeDevice);
            SavePairedDevices();
            again = true;
        }
        if (a.restoreDisplayNow && displayManager_) {
            auto r = displayManager_->Restore(true);
            if (r == RestoreOutcome::NotNeeded) r = displayManager_->RecoverFromCrashRecord(true);
            switch (r) {
                case RestoreOutcome::Restored:
                    shell_.ShowToast(L(L"Original display resolution restored.", L"Resolução original do monitor restaurada."), false, NowUs());
                    break;
                case RestoreOutcome::NotNeeded:
                    shell_.ShowToast(L(L"No temporary display switch is active.", L"Nenhuma troca temporária de resolução está ativa."), false, NowUs());
                    break;
                case RestoreOutcome::MonitorUnavailable:
                    shell_.ShowToast(L(L"The original monitor is no longer available.", L"O monitor original não está mais disponível."), true, NowUs());
                    break;
                case RestoreOutcome::SkippedManualChange:
                    shell_.ShowToast(L(L"Display was changed manually; no overwrite performed.", L"O monitor foi alterado manualmente; nenhuma sobrescrita feita."), false, NowUs());
                    break;
                case RestoreOutcome::Failed:
                    shell_.ShowToast(L(L"Failed to restore original display resolution.", L"Falha ao restaurar a resolução original do monitor."), true, NowUs());
                    break;
            }
            again = true;
        }
        if (a.update.check) updater_->Check();
        if (a.update.cancel) updater_->Cancel();
        if (a.update.install) updater_->Install();
        if (updater_->View().state == update::UpdateState::Ready && !closingForUpdate_ && (!server_ || server_->Stats().state == SessionState::Listening || !running_)) {
            if (updater_->SwapAndRestart()) {
                closingForUpdate_ = true;
                ::PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            }
        }
        if (a.settingsChanged) {
            updater_->SetFeed(config_.updateFeed);
            SetCurrentLanguage(appearance_.language.value_or(DetectSystemLanguage()));
            config_.language = appearance_.language;
            if (config_.allowLan) config_.useTls = true;
            if (hwnd_) (void)platform::ApplyNativeWindowTheme(hwnd_, appearance_.theme == client::ThemeChoice::Dark);
            lock_.SetExtraShortcut(config_.emergencyLockShortcut);
            UpdateLocalPriorityRawInput();
            if (coordinator_) coordinator_->UpdateConfig(config_);
            // The address picked in the list (the shell keeps an index into lan_).
            const int si = shell_.SelectedAddress();
            if (si >= 0 && si < static_cast<int>(lan_.size()) && lan_[si].address != selectedIp_) {
                selectedIp_ = lan_[si].address;
                selectedAvailable_ = true;
                // Hosting on another address: re-bind now (only while nobody is connected).
                if (running_ && config_.allowLan) restartNow = true;
            }
            if (auto p = AppFile(L"host_settings.conf")) {
                (void)client::WriteFileAtomically(*p, SerializeHostSettings(config_, selectedIp_));
            }
            if (auto p = AppFile(L"host_ui.conf")) (void)client::SaveClientSettings(*p, appearance_);
            UpdateTitle();
            again = true;
        }
        // LAN on/off while only listening: re-bind the socket now instead of asking the user to stop first.
        if (restartNow && running_ && !(server_ && server_->Stats().state == SessionState::Streaming)) {
            StopHosting();
            // Who can reach the host changed: the previous code must not keep working on the new network.
            if (auto nc = security::SessionCode::Generate()) {
                code_ = *nc;
                ++codeGeneration_;
            }
            StartHosting();
            shell_.ShowToast(!running_ ? L(L"Hosting stopped: see the message above.", L"Transmissão parada: veja a mensagem acima.")
                             : config_.allowLan ? std::format(L"{} {} — {}", L(L"Now listening on", L"Agora escutando em"), W(selectedIp_),
                                                               L(L"a new pairing code was created.", L"um novo código foi gerado."))
                                                : std::wstring(L(L"Network access off — only this PC can connect.", L"Acesso pela rede desligado — só este PC pode conectar.")),
                             !running_, NowUs());
            again = true;
        }
        return again;
    }

    GameDraft DraftFrom(const library::GameEntry& g) {
        GameDraft d;
        d.id = g.id;
        d.title = W(g.title);
        d.exe = g.executablePath;
        d.workDir = g.workingDirectory;
        d.args = g.launchArgs;
        d.gameExe = g.gameExecutablePath;
        d.steamAppId = g.steamAppId ? std::to_wstring(g.steamAppId) : std::wstring{};
        d.timeoutSec = std::to_wstring(g.launchTimeoutSec);
        d.attachIfRunning = g.attachIfRunning;
        d.enabled = g.remoteEnabled;
        return d;
    }

    void OnBrowse(BrowseTarget t, const std::optional<std::string>& coverFor) {
        constexpr const wchar_t* kExe = L"Executables (*.exe)\0*.exe\0";
        switch (t) {
            case BrowseTarget::NewGame: {
                const std::wstring exe = BrowseFile(hwnd_, kExe, L(L"Choose the game executable", L"Escolha o executável do jogo"));
                if (exe.empty()) return;
                GameDraft d;
                d.exe = exe;
                d.title = std::filesystem::path(exe).stem().wstring();
                d.timeoutSec = std::to_wstring(library::kDefaultLaunchTimeoutSec);
                if (auto manifest = DetectSteamApp(exe)) {
                    d.steamAppId = std::to_wstring(manifest->appId);
                    if (!manifest->name.empty()) d.title = W(manifest->name);
                    d.hint = std::format(L"{}: {} (AppID {})", L(L"Steam game detected", L"Jogo Steam detectado"), W(manifest->name), manifest->appId);
                }
                shell_.OpenEditor(std::move(d));
                break;
            }
            case BrowseTarget::EditorExe:
            case BrowseTarget::EditorGameExe: {
                auto* d = shell_.Editor();
                if (!d) return;
                const std::wstring exe = BrowseFile(hwnd_, kExe, L(L"Choose an executable", L"Escolha um executável"));
                if (exe.empty()) return;
                (t == BrowseTarget::EditorExe ? d->exe : d->gameExe) = exe;
                break;
            }
            case BrowseTarget::EditorWorkDir: {
                auto* d = shell_.Editor();
                if (!d) return;
                const std::wstring dir = BrowseFolder(hwnd_, L(L"Choose the working folder", L"Escolha a pasta de trabalho"));
                if (!dir.empty()) d->workDir = dir;
                break;
            }
            case BrowseTarget::Cover:
                if (coverFor) SetCover(*coverFor);
                break;
        }
    }

    void SetCover(const std::string& id) {
        const std::wstring art = BrowseFile(hwnd_, L"Images (*.png;*.jpg;*.jpeg;*.bmp)\0*.png;*.jpg;*.jpeg;*.bmp\0",
                                            L(L"Choose the cover image", L"Escolha a imagem de capa"));
        if (art.empty()) return;
        auto png = platform::LoadAndNormalizeCoverPng(art, library::kMaxPublicArtworkBytes);
        if (!png) {
            pendingError_ = W(png.error().Describe());
            return;
        }
        std::wstring stored = art;
        if (auto appData = platform::AppDataDirectory()) {
            const auto dir = *appData / L"covers";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const auto dest = dir / (W(id) + L".png");
            if (client::WriteFileAtomically(dest, std::string_view(reinterpret_cast<const char*>(png->data()), png->size()))) {
                stored = dest.wstring();
            }
        }
        {
            std::lock_guard lock(libraryMutex_);
            auto cur = library_->FindById(id);
            if (!cur) return;
            cur->artworkPath = stored;
            (void)library_->UpdateGame(std::move(*cur));
        }
        covers_.clear();
        LibraryChanged();
    }

    void SaveGame(GameDraft d) {
        auto fail = [&](std::wstring msg) {
            d.error = std::move(msg);
            shell_.OpenEditor(std::move(d));
        };
        library::GameEntry e;
        if (!d.id.empty()) {
            std::lock_guard lock(libraryMutex_);
            if (auto cur = library_->FindById(d.id)) e = *cur;
        }
        e.title = platform::WideToUtf8(d.title);
        e.executablePath = d.exe;
        e.workingDirectory = d.workDir;
        e.launchArgs = d.args;
        e.gameExecutablePath = d.gameExe;
        e.attachIfRunning = d.attachIfRunning;
        e.remoteEnabled = d.enabled;
        if (e.title.empty()) return fail(L(L"Enter a title.", L"Digite um título."));
        if (auto st = library::ValidateExecutablePath(e.executablePath); !st) return fail(W(st.error().message));
        if (!e.gameExecutablePath.empty()) {
            if (auto st = library::ValidateExecutablePath(e.gameExecutablePath); !st) return fail(W(st.error().message));
        }
        e.steamAppId = 0;
        if (!d.steamAppId.empty() && d.steamAppId != L"0") {
            auto id = ParseUInt(platform::WideToUtf8(d.steamAppId), 1, 999'999'999u);
            if (!id) return fail(L(L"The Steam AppID must be a number.", L"O AppID da Steam precisa ser um número."));
            if (auto v = VerifySteamAppForExecutable(*id, e.executablePath); !v) {
                return fail(std::format(L"{} {}", L(L"Steam AppID not accepted:", L"AppID da Steam não aceito:"), W(v.error().message)));
            }
            e.steamAppId = *id;
        }
        auto to = ParseUInt(platform::WideToUtf8(d.timeoutSec.empty() ? L"90" : d.timeoutSec), library::kMinLaunchTimeoutSec, library::kMaxLaunchTimeoutSec);
        if (!to) {
            return fail(std::format(L"{} {}–{}", L(L"Wait time must be between", L"O tempo de espera precisa estar entre"), library::kMinLaunchTimeoutSec,
                                    library::kMaxLaunchTimeoutSec));
        }
        e.launchTimeoutSec = *to;
        const bool adding = d.id.empty();
        if (adding) e.id = library::GenerateGameId(e.title);
        if (auto st = library::ValidateGameEntry(e); !st) return fail(W(st.error().message));
        Status st;
        {
            std::lock_guard lock(libraryMutex_);
            st = adding ? library_->AddGame(e) : library_->UpdateGame(e);
        }
        if (!st) return fail(W(st.error().message));
        shell_.CloseEditor();
        shell_.ShowToast(std::format(L"{} {}", d.title, adding ? L(L"was added to the library.", L"foi adicionado à biblioteca.")
                                                               : L(L"was saved.", L"foi salvo.")),
                         false, NowUs());
        LibraryChanged();
    }

    void LibraryChanged() {
        {
            std::lock_guard lock(libraryMutex_);
            if (auto st = library_->Save(gamesPath_); !st) ORBIT_LOG_WARN("library", "failed to save games library: {}", st.error().Describe());
        }
        if (coordinator_ && server_ && server_->Mode() == HostMode::GameOnly) server_->SendGameCatalog(coordinator_->BuildPublicCatalog());
    }

    // Maps the stored address onto the adapters that are up now. Never switches to another adapter
    // silently: when the stored address is gone, the UI says so and hosting does not bind elsewhere.
    void SyncSelectedAddress() {
        const auto choice = ResolveAddressChoice(lan_, selectedIp_);
        selectedIp_ = choice.address;
        selectedAvailable_ = choice.index >= 0;
        shell_.SetSelectedAddress(choice.index);
    }

    void SavePairedDevices() {
        if (auto p = security::PairedDevices::DefaultPath()) {
            if (auto st = pairedDevices_->Save(*p); !st) ORBIT_LOG_WARN("security", "failed to save paired devices: {}", st.error().Describe());
        }
    }

    void StartHosting() {
        if (config_.allowLan) {
            config_.useTls = true;
            // R4.2: listen only on the address the user chose (Ethernet, Wi-Fi, Radmin VPN, ...), the same
            // one written in the invitation, instead of every adapter (0.0.0.0).
            lan_ = EnumerateLanAddresses();
            SyncSelectedAddress();
            if (selectedIp_.empty()) {
                pendingError_ = L(L"No network address is available on this PC. Connect to a network or VPN, then try again.",
                                  L"Nenhum endereço de rede disponível neste PC. Conecte-se a uma rede ou VPN e tente de novo.");
                return;
            }
            if (!selectedAvailable_) {
                pendingError_ = std::format(L"{} {} {}", L(L"The chosen address", L"O endereço escolhido"), W(selectedIp_),
                                            L(L"is not on any active adapter now (VPN disconnected?). Choose an address under \"Connect another computer\".",
                                              L"não está em nenhum adaptador ativo agora (VPN desconectada?). Escolha um endereço em \"Conectar outro computador\"."));
                return;
            }
            config_.bindAddress = selectedIp_;
        } else {
            config_.bindAddress = "127.0.0.1";
        }
        if (auto st = config_.Validate(); !st) {
            pendingError_ = W(st.error().Describe());
            return;
        }
        auto output = platform::FindOutput(config_.displayIndex);
        if (!output) {
            pendingError_ = W(output.error().Describe());
            return;
        }
        const auto& dc = output->desc.DesktopCoordinates;
        {
            auto ctx = platform::CreateD3D11Device(output->adapter.Get());
            if (!ctx) {
                pendingError_ = W(ctx.error().Describe());
                return;
            }
            const auto probe = encoder::ProbeNvenc(ctx->device.Get());
            hostEncodeMask_ = encoder::NvencEncodeMask(probe);  // R7.0
            if (!probe.sessionOpened) {
                pendingError_ = std::format(L"{} '{}': {}", L(L"NVIDIA hardware encoding (NVENC) is not available on", L"A codificação por hardware NVIDIA (NVENC) não está disponível em"),
                                            W(platform::AdapterName(output->adapter.Get())), W(probe.error));
                return;
            }
        }
        StreamServerCallbacks callbacks;
        callbacks.consent = [](const std::string& name, const std::string& peer) { return AskLocalUserConsent(name, peer); };
        callbacks.getCatalog = [this] { return coordinator_ ? coordinator_->BuildPublicCatalog() : net::GameCatalogMsg{}; };
        callbacks.onStreamingStarted = [this] { if (coordinator_) coordinator_->OnClientConnected(); };
        callbacks.onStreamingStopped = [this] { if (coordinator_) coordinator_->OnClientDisconnected(); };
        callbacks.onKeyframeRequested = [this] { if (coordinator_) coordinator_->RequestKeyframe(); };
        callbacks.onLaunchGame = [this](const std::string& id) { if (coordinator_) coordinator_->RequestLaunchGame(id); };
        callbacks.onStopGame = [this] { if (coordinator_) coordinator_->RequestStopGame(); };
        callbacks.onCloseGameAndDisconnect = [this] { if (coordinator_) (void)coordinator_->RequestCloseGameAndDisconnect(); };
        callbacks.onInputEvent = [this](const net::InputEventMsg& ev) { if (coordinator_) coordinator_->OnRemoteInput(ev); };
        callbacks.onGamepadState = [this](const net::GamepadStateV2Msg& gp) { if (coordinator_) coordinator_->OnRemoteGamepad(gp); };
        callbacks.onGamepadMalformed = [this] { if (coordinator_) coordinator_->OnGamepadMalformed(); };
        callbacks.onClientGamepadSupport = [this](bool on) { if (coordinator_) coordinator_->OnClientGamepadSupport(on); };
        callbacks.onClientPreferences = [this](const net::ClientPreferencesMsg& p) { if (coordinator_) coordinator_->SetClientPreferences(p); };
        callbacks.onClientCodecCaps = [this](const net::CodecCapsMsg& c) { if (coordinator_) coordinator_->SetClientCodecCaps(c); };

        server_ = std::make_unique<StreamServer>(config_, code_, std::move(callbacks));
        server_->SetHostMode(config_.desktopDiagnostic ? HostMode::DesktopDiagnostic : HostMode::GameOnly);
        {
            auto p = security::PairedDevices::DefaultPath();
            server_->SetPairedDevices(pairedDevices_, p ? *p : std::filesystem::path{});
        }
        if (config_.useTls && tlsIdentity_) server_->SetTlsIdentity(tlsIdentity_);
        coordinator_ = std::make_unique<GameSessionCoordinator>(config_, *server_, library_, libraryMutex_, displayManager_);
        server_->SetHostEncodeMask(hostEncodeMask_);
        coordinator_->SetHostEncodeMask(hostEncodeMask_);
        coordinator_->SetHostAudioControl(hostAudio_);
        ORBIT_LOG_INFO("host", "NVENC codecs on this GPU: {}", CodecMaskText(hostEncodeMask_));
        if (lock_.Locked()) coordinator_->SetHostInputLocked(true);  // locked in the menu: the session starts blocked
        for (const auto& [device, vk] : deviceButtons_) coordinator_->ObserveLocalButton(vk, true);
        streamCfg_ = {};
        streamCfg_.codec = 1;
        streamCfg_.width = static_cast<std::uint16_t>(config_.video.width);
        streamCfg_.height = static_cast<std::uint16_t>(config_.video.height);
        streamCfg_.fps = static_cast<std::uint16_t>(config_.video.fps);
        streamCfg_.bitrateKbps = config_.video.bitrateKbps;
        streamCfg_.sourceWidth = static_cast<std::uint16_t>(dc.right - dc.left);
        streamCfg_.sourceHeight = static_cast<std::uint16_t>(dc.bottom - dc.top);
        server_->SetStreamConfig(streamCfg_);
        if (auto st = server_->Start(); !st) {
            coordinator_.reset();
            server_.reset();
            pendingError_ = std::format(L"{} {}", L(L"Could not start hosting:", L"Não foi possível iniciar a transmissão:"), W(st.error().Describe()));
            return;
        }
        running_ = true;
        // R8.1 Mode B: a Host that already has its room publishes it by itself, so saved Clients connect with one click.
        if (!config_.rendezvousUrl.empty() && net::RendezvousClient::ValidRoom(config_.rendezvousRoom)) StartDirect();
        UpdateTitle();
    }

    // Direct P2P. Mode A: one code, one connection. Mode B: the room stays published until cancelled.
    void StartDirect() {
        if (!server_ || !tlsIdentity_) return;
        StreamServer* srv = server_.get();
        auto serve = [srv](std::shared_ptr<net::DirectLink> link) {
            StreamServer::DirectMediaOptions media;
            media.socketFactory = [link] { return link->OpenMediaSocket(); };
            media.payloadBudget = link->PayloadBudget();
            media.natType = net::DirectController::NatText(link->Nat().mapping, true);
            if (auto st = srv->ServeDirectStream(link->OpenControlStream(), "p2p", std::move(media)); !st) {
                ORBIT_LOG_WARN("p2p", "direct session refused: {}", st.error().Describe());
            }
        };
        if (config_.rendezvousUrl.empty()) {
            direct_.BeginHost(tlsIdentity_->FingerprintBytes(), {}, std::move(serve));
            return;
        }
        net::DirectHostService sv;
        sv.room = config_.rendezvousRoom;
        sv.sessionActive = [srv] {
            const auto st = srv->Stats().state;
            return st == SessionState::Streaming || st == SessionState::Handshaking;
        };
        direct_.BeginHostService(tlsIdentity_->FingerprintBytes(), config_.rendezvousUrl, std::move(sv), std::move(serve));
    }

    void StopHosting() {
        direct_.Cancel();
        if (!running_ && !server_ && !coordinator_) return;
        running_ = false;
        if (coordinator_) coordinator_->Shutdown();
        if (server_) server_->Stop();
        coordinator_.reset();
        server_.reset();
        config_.allowRemoteInput = false;
        sessionStartUs_ = 0;
        UpdateTitle();
    }

    void UpdateTitle() {
        if (!hwnd_) return;
        const std::wstring t = std::format(L"OrbitStream Host {}{}", W(kVersionString),
                                           running_ ? std::wstring(L(L" — hosting", L" — transmitindo")) : std::wstring{});
        ::SetWindowTextW(hwnd_, t.c_str());
    }

    std::wstring ReadClipboard() {
        std::wstring out;
        // Another program (remote desktop clipboard sync, clipboard history) may hold the clipboard for a moment.
        bool open = false;
        for (int i = 0; i < 20 && !(open = ::OpenClipboard(hwnd_) != FALSE); ++i) ::Sleep(10);
        if (!open) return out;
        if (HANDLE h = ::GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* p = static_cast<const wchar_t*>(::GlobalLock(h))) {
                out.assign(p, wcsnlen(p, 4096));
                ::GlobalUnlock(h);
            }
        }
        ::CloseClipboard();
        return out;
    }

    void WriteClipboard(std::wstring_view text) {
        if (!::OpenClipboard(hwnd_)) return;
        ::EmptyClipboard();
        if (HGLOBAL g = ::GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t))) {
            auto* p = static_cast<wchar_t*>(::GlobalLock(g));
            std::copy(text.begin(), text.end(), p);
            p[text.size()] = 0;
            ::GlobalUnlock(g);
            if (!::SetClipboardData(CF_UNICODETEXT, g)) ::GlobalFree(g);
        }
        ::CloseClipboard();
    }

    HostConfig config_;
    security::SessionCode code_;
    std::filesystem::path gamesPath_;
    std::shared_ptr<library::GameLibrary> library_;
    std::mutex libraryMutex_;
    std::shared_ptr<security::PairedDevices> pairedDevices_;
    std::shared_ptr<security::TlsIdentity> tlsIdentity_;
    std::vector<LanAddress> lan_;
    std::uint64_t codeGeneration_ = 1;  // bumped whenever code_ is replaced (all pages read code_ through the model)
    std::string selectedIp_;        // address for LAN/VPN access, persisted as the IP itself ("#n" = legacy index)
    bool selectedAvailable_ = true;  // that address exists on an adapter that is up right now
    std::vector<DisplayView> displays_;
    std::shared_ptr<audio::HostAudioControl> hostAudio_;
    std::unique_ptr<update::AutoUpdater> updater_;  // R9.0
    bool updateAnnounced_ = false, closingForUpdate_ = false;
    std::wstring gpuName_;
    client::ClientSettings appearance_;
    HostShell shell_;
    ui::Canvas canvas_;
    ui::Ui ui_;
    std::unique_ptr<renderer::D3D11Renderer> renderer_;
    std::unique_ptr<ui::AccessibleTree> a11y_;
    std::map<std::wstring, platform::ComPtr<ID2D1Bitmap>> covers_;
    std::vector<ui::InputEvent> events_;
    std::vector<SteamAppView> steamApps_;
    std::vector<InstalledSteamApp> installedSteam_;
    bool steamScanned_ = false, steamFound_ = false;
    std::wstring pendingError_;

    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;
    bool minimized_ = false, paintPending_ = false, animTimer_ = false, trackingLeave_ = false;
    bool running_ = false;
    EmergencyLock lock_{[this](bool locked) { OnLockChanged(locked); }};
    std::set<std::pair<HANDLE, UINT>> deviceButtons_;
    bool rawSinkRegistered_ = false, trayAdded_ = false;
    std::unique_ptr<StreamServer> server_;
    net::DirectController direct_;  // R8.0: declared after server_ so it is destroyed (and joined) first
    std::shared_ptr<DisplayManager> displayManager_;
    std::unique_ptr<GameSessionCoordinator> coordinator_;
    std::uint8_t hostEncodeMask_ = 0x01;  // R7.0: kCodecMaskH264 until NVENC is probed
    net::StreamConfigMsg streamCfg_;
    std::int64_t sessionStartUs_ = 0, lastSampleUs_ = 0;
    platform::ProcessMetrics proc_;
    std::optional<diagnostics::GpuUsageSampler> gpu_;
    platform::ProcessSample procSample_;
    diagnostics::GpuEngineUsage gpuSample_;

    friend LRESULT CALLBACK HostWndProc(HWND, UINT, WPARAM, LPARAM);
};

ui::InputEvent Mouse(HostWindowState& s, ui::InputEvent::Type t, LPARAM lp, int button = 0) {
    ui::InputEvent e;
    e.type = t;
    e.x = static_cast<float>(static_cast<short>(LOWORD(lp))) / s.Scale();
    e.y = static_cast<float>(static_cast<short>(HIWORD(lp))) / s.Scale();
    e.button = button;
    e.shift = ::GetKeyState(VK_SHIFT) < 0;  // Shift+click extends a text selection
    e.ctrl = ::GetKeyState(VK_CONTROL) < 0;
    return e;
}

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* s = reinterpret_cast<HostWindowState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (((msg >= WM_KEYFIRST && msg <= WM_KEYLAST) || (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST)) &&
        static_cast<ULONG_PTR>(::GetMessageExtraInfo()) == input::kOrbitInjectedExtraInfo) return 0;
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            break;
        }
        case WM_CREATE:
            return s && s->Init(hwnd) ? 0 : -1;
        case WM_GETOBJECT:
            if (s) {
                if (LRESULT r = s->GetObject(wp, lp)) return r;
            }
            break;
        case WM_SIZE:
            if (s) {
                s->SetMinimized(wp == SIZE_MINIMIZED);
                if (wp != SIZE_MINIMIZED) s->OnResize(LOWORD(lp), HIWORD(lp));
            }
            return 0;
        case WM_DPICHANGED: {
            if (s) s->SetDpi(HIWORD(wp));
            const auto* r = reinterpret_cast<const RECT*>(lp);
            ::SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            const UINT dpi = ::GetDpiForWindow(hwnd);
            mmi->ptMinTrackSize = {MulDiv(720, dpi, 96), MulDiv(520, dpi, 96)};
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            ::BeginPaint(hwnd, &ps);
            ::EndPaint(hwnd, &ps);
            if (s) s->Paint();
            return 0;
        }
        case WM_TIMER:
            if (s) s->OnTimer(wp);
            return 0;
        case WM_MOUSEMOVE:
            if (s) {
                if (!s->trackingLeave_) {
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    s->trackingLeave_ = ::TrackMouseEvent(&tme) != FALSE;
                }
                s->PushEvent(Mouse(*s, ui::InputEvent::Type::MouseMove, lp));
            }
            return 0;
        case WM_MOUSELEAVE:
            if (s) {
                s->trackingLeave_ = false;
                s->PushEvent({ui::InputEvent::Type::MouseLeave});
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
            if (s) {
                const bool down = msg != WM_LBUTTONUP && msg != WM_RBUTTONUP;
                const int button = (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? 1 : 0;
                if (down) ::SetCapture(hwnd);
                else ::ReleaseCapture();
                s->PushEvent(Mouse(*s, down ? ui::InputEvent::Type::MouseDown : ui::InputEvent::Type::MouseUp, lp, button));
            }
            return 0;
        case WM_MOUSEWHEEL:
            if (s) {
                POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
                ::ScreenToClient(hwnd, &pt);
                ui::InputEvent e = Mouse(*s, ui::InputEvent::Type::Wheel, MAKELPARAM(pt.x, pt.y));
                e.wheel = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
                s->PushEvent(e);
            }
            return 0;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (s && s->OnEmergencyKeyDown(static_cast<UINT>(wp), (lp & (1 << 30)) != 0)) return 0;
            if (s) {
                ui::InputEvent e;
                e.type = ui::InputEvent::Type::KeyDown;
                e.vk = static_cast<std::uint32_t>(wp);
                e.ctrl = ::GetKeyState(VK_CONTROL) < 0;
                e.shift = ::GetKeyState(VK_SHIFT) < 0;
                e.alt = ::GetKeyState(VK_MENU) < 0;
                s->PushEvent(e);
                if (msg == WM_SYSKEYDOWN && wp != VK_F4) return 0;
            }
            break;
        case WM_SYSCHAR: return 0;
        case WM_CHAR:
            if (s && wp >= 0x20 && wp != 0x7F) {
                ui::InputEvent e;
                e.type = ui::InputEvent::Type::Char;
                e.ch = static_cast<wchar_t>(wp);
                s->PushEvent(e);
            }
            return 0;
        case WM_HOTKEY:
            if (s) (void)s->OnHotkey(static_cast<int>(wp));
            return 0;
        case WM_INPUT_DEVICE_CHANGE:
            if (s && wp == GIDC_REMOVAL) s->OnDeviceRemoved(reinterpret_cast<HANDLE>(lp));
            return 0;
        case WM_INPUT:
            if (s) s->OnRawInput(lp);
            break;
        case HostWindowState::kWmTrayIcon:
            if (s && (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU)) s->ShowTrayMenu();
            else if (s && lp == WM_LBUTTONDBLCLK) {
                if (::IsIconic(hwnd)) ::ShowWindow(hwnd, SW_RESTORE);
                ::ShowWindow(hwnd, SW_SHOW);
                ::SetForegroundWindow(hwnd);
            }
            return 0;
        case WM_CLOSE:
            if (s) s->CleanupWindowHooks();
            ::KillTimer(hwnd, kTimerStats);
            ::KillTimer(hwnd, kTimerAnim);
            ::DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (s) s->CleanupWindowHooks();
            ::PostQuitMessage(0);
            return 0;
        default: break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int RunHostWindow(HostConfig initialConfig, security::SessionCode sessionCode, std::filesystem::path gamesLibraryPath) {
    platform::ComScope com;
    const HINSTANCE inst = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = HostWndProc;
    wc.hInstance = inst;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED));
    wc.hIconSm = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON),
                                                 ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    if (!wc.hIcon) wc.hIcon = ::LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = L"OrbitStreamHostWindow";
    ::RegisterClassExW(&wc);

    HostWindowState state(std::move(initialConfig), std::move(sessionCode), std::move(gamesLibraryPath));
    const UINT dpi = ::GetDpiForSystem();
    RECT work{};
    ::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    RECT rc{0, 0, MulDiv(1240, dpi, 96), MulDiv(820, dpi, 96)};
    ::AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
    const int w = std::min<int>(rc.right - rc.left, work.right - work.left);
    const int h = std::min<int>(rc.bottom - rc.top, work.bottom - work.top);
    HWND hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"OrbitStream Host", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, w, h,
                                  nullptr, nullptr, inst, &state);
    if (!hwnd) {
        ::MessageBoxW(nullptr, L"OrbitStream Host could not create its window (Direct3D 11 unavailable?). See the log for details.",
                      L"OrbitStream Host", MB_ICONERROR);
        return 1;
    }
    ::ShowWindow(hwnd, SW_SHOWDEFAULT);  // honours the shortcut's "Run: minimized/maximized"
    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return 0;
}

}  // namespace orbit::host
