#include "input/VirtualGamepad.h"

#include <windows.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <map>
#include <optional>

#include "core/Log.h"
#include "platform/Win32.h"

namespace orbit::input {

GamepadReport ToReport(const net::GamepadStateV2Msg& m) noexcept {
    GamepadReport r;
    r.buttons = static_cast<std::uint16_t>(m.buttons & net::kGamepadValidButtons);
    r.leftTrigger = m.leftTrigger;
    r.rightTrigger = m.rightTrigger;
    r.thumbLX = m.thumbLX;
    r.thumbLY = m.thumbLY;
    r.thumbRX = m.thumbRX;
    r.thumbRY = m.thumbRY;
    return r;
}

std::string_view ToString(GamepadGate g) noexcept {
    switch (g) {
        case GamepadGate::Allowed: return "allowed";
        case GamepadGate::Disabled: return "remote input disabled";
        case GamepadGate::Locked: return "host input locked";
        case GamepadGate::LocalPriority: return "local user priority";
        case GamepadGate::Unfocused: return "game window not focused";
    }
    return "?";
}

int GamepadCounters::ConnectedCount() const noexcept {
    int n = 0;
    for (int i = 0; i < 4; ++i) n += (connectedSlots >> i) & 1;
    return n;
}

// ---- Mock backend ------------------------------------------------------------------------------------------

bool MockVirtualGamepadBackend::Plug(int slot) {
    std::lock_guard lock(mu_);
    if (!available_ || slot < 0 || slot >= 4) return false;
    if (!plugged_[slot]) ++plugs_;
    plugged_[slot] = true;
    last_[slot] = {};
    return true;
}

bool MockVirtualGamepadBackend::Update(int slot, const GamepadReport& report) {
    std::lock_guard lock(mu_);
    if (slot < 0 || slot >= 4 || !plugged_[slot]) return false;
    last_[slot] = report;
    ++updates_;
    return true;
}

void MockVirtualGamepadBackend::Unplug(int slot) {
    std::lock_guard lock(mu_);
    if (slot < 0 || slot >= 4 || !plugged_[slot]) return;
    plugged_[slot] = false;
    ++unplugs_;
}

void MockVirtualGamepadBackend::SetRumbleSink(RumbleSink sink) {
    std::lock_guard lock(mu_);
    sink_ = std::move(sink);
}

void MockVirtualGamepadBackend::EmitRumble(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor) {
    RumbleSink sink;
    {
        std::lock_guard lock(mu_);
        if (slot < 0 || slot >= 4 || !plugged_[slot]) return;  // like ViGEm: only a plugged target notifies
        sink = sink_;
    }
    if (sink) sink(slot, largeMotor, smallMotor);
}

bool MockVirtualGamepadBackend::IsPlugged(int slot) const {
    std::lock_guard lock(mu_);
    return slot >= 0 && slot < 4 && plugged_[slot];
}
GamepadReport MockVirtualGamepadBackend::Last(int slot) const {
    std::lock_guard lock(mu_);
    return slot >= 0 && slot < 4 ? last_[slot] : GamepadReport{};
}
int MockVirtualGamepadBackend::Updates() const {
    std::lock_guard lock(mu_);
    return updates_;
}
int MockVirtualGamepadBackend::Plugs() const {
    std::lock_guard lock(mu_);
    return plugs_;
}
int MockVirtualGamepadBackend::Unplugs() const {
    std::lock_guard lock(mu_);
    return unplugs_;
}

// ---- ViGEmBus backend (ViGEmClient.dll loaded at run time, minimal C ABI) ----------------------------------
namespace {

constexpr int kVigemErrorNone = 0x20000000;

struct XusbReport {  // XUSB_REPORT
    USHORT wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
};
static_assert(sizeof(XusbReport) == 12);

using PClient = void*;
using PTarget = void*;
// ViGEmClient >= 1.17 passes a user-data pointer as the last argument; older builds do not. The callback below never
// reads it: targets are mapped back to (backend, slot) through a registry instead.
using X360Notification = void(CALLBACK*)(PClient, PTarget, UCHAR largeMotor, UCHAR smallMotor, UCHAR ledNumber, LPVOID userData);

struct VigemApi {
    PClient(__cdecl* alloc)() = nullptr;
    void(__cdecl* free)(PClient) = nullptr;
    int(__cdecl* connect)(PClient) = nullptr;
    void(__cdecl* disconnect)(PClient) = nullptr;
    PTarget(__cdecl* x360Alloc)() = nullptr;
    void(__cdecl* targetFree)(PTarget) = nullptr;
    int(__cdecl* targetAdd)(PClient, PTarget) = nullptr;
    int(__cdecl* targetRemove)(PClient, PTarget) = nullptr;
    int(__cdecl* x360Update)(PClient, PTarget, XusbReport) = nullptr;
    int(__cdecl* x360RegisterNotification)(PClient, PTarget, X360Notification, LPVOID) = nullptr;  // optional
    void(__cdecl* x360UnregisterNotification)(PTarget) = nullptr;                                 // optional
};

template <typename F>
bool Resolve(HMODULE m, const char* name, F& fn) {
    fn = reinterpret_cast<F>(reinterpret_cast<void*>(::GetProcAddress(m, name)));
    return fn != nullptr;
}

class ViGEmGamepadBackend;

// target -> (backend, slot) for rumble notifications (ViGEm calls back on its own thread).
std::mutex g_registryMutex;
std::map<PTarget, std::pair<ViGEmGamepadBackend*, int>> g_registry;

class ViGEmGamepadBackend final : public IVirtualGamepadBackend {
public:
    explicit ViGEmGamepadBackend(std::wstring dirOverride) : dirOverride_(std::move(dirOverride)) {}
    ~ViGEmGamepadBackend() override {
        for (int s = 0; s < 4; ++s) Unplug(s);
        std::lock_guard lock(mu_);
        if (client_) {
            api_.disconnect(client_);
            api_.free(client_);
            client_ = nullptr;
        }
        if (dll_) ::FreeLibrary(dll_);
        dll_ = nullptr;
    }

    bool Initialize() override {
        std::lock_guard lock(mu_);
        if (attempted_) return ready_;
        attempted_ = true;
        std::wstring from;
        dll_ = LoadDll(from);
        if (!dll_) {
            status_ = "ViGEmClient.dll not found (place it next to OrbitStreamHost.exe and install the ViGEmBus driver)";
            ORBIT_LOG_INFO("gamepad", "ViGEmBus not available; keyboard/mouse unaffected ({})", status_);
            return false;
        }
        const bool ok = Resolve(dll_, "vigem_alloc", api_.alloc) && Resolve(dll_, "vigem_free", api_.free) &&
                        Resolve(dll_, "vigem_connect", api_.connect) && Resolve(dll_, "vigem_disconnect", api_.disconnect) &&
                        Resolve(dll_, "vigem_target_x360_alloc", api_.x360Alloc) &&
                        Resolve(dll_, "vigem_target_free", api_.targetFree) && Resolve(dll_, "vigem_target_add", api_.targetAdd) &&
                        Resolve(dll_, "vigem_target_remove", api_.targetRemove) &&
                        Resolve(dll_, "vigem_target_x360_update", api_.x360Update);
        (void)Resolve(dll_, "vigem_target_x360_register_notification", api_.x360RegisterNotification);
        (void)Resolve(dll_, "vigem_target_x360_unregister_notification", api_.x360UnregisterNotification);
        if (!ok) {
            status_ = "ViGEmClient.dll does not export the expected functions";
            ORBIT_LOG_WARN("gamepad", "ViGEmBus not available; keyboard/mouse unaffected ({})", status_);
            ::FreeLibrary(dll_);
            dll_ = nullptr;
            return false;
        }
        client_ = api_.alloc();
        const int err = client_ ? api_.connect(client_) : 0;
        if (!client_ || err != kVigemErrorNone) {
            status_ = std::format("ViGEmBus driver not installed or not running (vigem_connect 0x{:08X})", static_cast<unsigned>(err));
            ORBIT_LOG_INFO("gamepad", "ViGEmBus not available; keyboard/mouse unaffected ({})", status_);
            if (client_) api_.free(client_);
            client_ = nullptr;
            ::FreeLibrary(dll_);
            dll_ = nullptr;
            return false;
        }
        ready_ = true;
        status_ = "ViGEmBus ready";
        ORBIT_LOG_INFO("gamepad", "ViGEmBus ready (ViGEmClient.dll from {}; rumble {})", platform::WideToUtf8(from),
                       api_.x360RegisterNotification ? "supported" : "not supported by this ViGEmClient.dll");
        return true;
    }

    [[nodiscard]] bool Available() const override {
        std::lock_guard lock(mu_);
        return ready_;
    }
    [[nodiscard]] std::string Status() const override {
        std::lock_guard lock(mu_);
        return attempted_ ? status_ : "not initialised";
    }

    bool Plug(int slot) override {
        std::lock_guard lock(mu_);
        if (!ready_ || slot < 0 || slot >= 4) return false;
        if (targets_[slot]) return true;
        PTarget t = api_.x360Alloc();
        if (!t) return false;
        const int err = api_.targetAdd(client_, t);
        if (err != kVigemErrorNone) {
            api_.targetFree(t);
            ORBIT_LOG_WARN("gamepad", "virtual Xbox 360 controller for slot {} could not be plugged (0x{:08X})", slot,
                           static_cast<unsigned>(err));
            return false;
        }
        targets_[slot] = t;
        if (api_.x360RegisterNotification) {
            {
                std::lock_guard reg(g_registryMutex);
                g_registry[t] = {this, slot};
            }
            if (api_.x360RegisterNotification(client_, t, &ViGEmGamepadBackend::OnNotification, nullptr) != kVigemErrorNone) {
                std::lock_guard reg(g_registryMutex);
                g_registry.erase(t);
            }
        }
        ORBIT_LOG_INFO("gamepad", "virtual Xbox 360 controller plugged for slot {}", slot);
        return true;
    }

    bool Update(int slot, const GamepadReport& r) override {
        std::lock_guard lock(mu_);
        if (!ready_ || slot < 0 || slot >= 4 || !targets_[slot]) return false;
        const XusbReport x{r.buttons, r.leftTrigger, r.rightTrigger, r.thumbLX, r.thumbLY, r.thumbRX, r.thumbRY};
        return api_.x360Update(client_, targets_[slot], x) == kVigemErrorNone;
    }

    void Unplug(int slot) override {
        PTarget t = nullptr;
        {
            std::lock_guard lock(mu_);
            if (slot < 0 || slot >= 4 || !targets_[slot]) return;
            t = targets_[slot];
            targets_[slot] = nullptr;
        }
        {
            std::lock_guard reg(g_registryMutex);  // no rumble for this target from now on
            g_registry.erase(t);
        }
        // Unregistering joins ViGEm's notification thread: done without mu_ / registry locks held.
        if (api_.x360UnregisterNotification) api_.x360UnregisterNotification(t);
        std::lock_guard lock(mu_);
        if (client_) {
            const XusbReport neutral{};
            (void)api_.x360Update(client_, t, neutral);
            (void)api_.targetRemove(client_, t);
        }
        api_.targetFree(t);
        ORBIT_LOG_INFO("gamepad", "virtual Xbox 360 controller unplugged for slot {}", slot);
    }

    void SetRumbleSink(RumbleSink sink) override {
        std::lock_guard lock(sinkMu_);
        sink_ = std::make_shared<RumbleSink>(std::move(sink));
    }

private:
    static void CALLBACK OnNotification(PClient, PTarget target, UCHAR largeMotor, UCHAR smallMotor, UCHAR, LPVOID) {
        ViGEmGamepadBackend* self = nullptr;
        int slot = -1;
        {
            std::lock_guard reg(g_registryMutex);
            const auto it = g_registry.find(target);
            if (it == g_registry.end()) return;
            self = it->second.first;
            slot = it->second.second;
        }
        std::shared_ptr<RumbleSink> sink;
        {
            std::lock_guard lock(self->sinkMu_);
            sink = self->sink_;
        }
        if (sink && *sink) (*sink)(slot, largeMotor, smallMotor);
    }

    HMODULE LoadDll(std::wstring& from) const {
        auto tryPath = [&](const std::filesystem::path& p) -> HMODULE {
            std::error_code ec;
            if (!p.is_absolute() || !std::filesystem::is_regular_file(p, ec)) return nullptr;
            HMODULE m = ::LoadLibraryExW(p.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (m) from = p.wstring();
            return m;
        };
        if (!dirOverride_.empty()) return tryPath(std::filesystem::path(dirOverride_) / L"ViGEmClient.dll");
        wchar_t exe[MAX_PATH]{};
        const DWORD n = ::GetModuleFileNameW(nullptr, exe, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            if (HMODULE m = tryPath(std::filesystem::path(exe).parent_path() / L"ViGEmClient.dll")) return m;
        }
        if (HMODULE m = ::LoadLibraryExW(L"ViGEmClient.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
            from = L"System32";
            return m;
        }
        // Absolute PATH directories only (never the current directory or relative entries).
        std::wstring path(32767, L'\0');
        const DWORD len = ::GetEnvironmentVariableW(L"PATH", path.data(), static_cast<DWORD>(path.size()));
        path.resize(len < path.size() ? len : 0);
        std::size_t start = 0;
        while (start <= path.size()) {
            const std::size_t end = path.find(L';', start);
            std::wstring dir = path.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!dir.empty() && dir.front() == L'"' && dir.back() == L'"' && dir.size() >= 2) dir = dir.substr(1, dir.size() - 2);
            if (!dir.empty()) {
                if (HMODULE m = tryPath(std::filesystem::path(dir) / L"ViGEmClient.dll")) return m;
            }
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        return nullptr;
    }

    const std::wstring dirOverride_;
    mutable std::mutex mu_;
    bool attempted_ = false, ready_ = false;
    std::string status_;
    HMODULE dll_ = nullptr;
    VigemApi api_;
    PClient client_ = nullptr;
    std::array<PTarget, 4> targets_{};
    std::mutex sinkMu_;
    std::shared_ptr<RumbleSink> sink_;
};

}  // namespace

std::unique_ptr<IVirtualGamepadBackend> CreateViGEmGamepadBackend(std::wstring dllDirectoryOverride) {
    return std::make_unique<ViGEmGamepadBackend>(std::move(dllDirectoryOverride));
}

// ---- Manager -------------------------------------------------------------------------------------------------

VirtualGamepadManager::VirtualGamepadManager(std::unique_ptr<IVirtualGamepadBackend> backend) : backend_(std::move(backend)) {
    for (auto& r : rumbleOpen_) r = false;
    for (auto& r : lastRumble_) r = 0;
    if (backend_) {
        available_ = backend_->Initialize();
        backend_->SetRumbleSink([this](int slot, std::uint8_t l, std::uint8_t s) { OnBackendRumble(slot, l, s); });
    }
}

VirtualGamepadManager::~VirtualGamepadManager() {
    {
        std::lock_guard lock(mu_);
        UnplugLocked();
    }
    if (backend_) backend_->SetRumbleSink({});
    backend_.reset();  // the ViGEm backend disconnects from the bus here
}

void VirtualGamepadManager::SetRumbleHandler(std::function<void(const net::GamepadRumbleMsg&)> handler) {
    std::lock_guard lock(rumbleMu_);
    rumbleHandler_ = std::move(handler);
}

void VirtualGamepadManager::OnBackendRumble(int slot, std::uint8_t largeMotor, std::uint8_t smallMotor) {
    if (slot < 0 || slot >= 4 || !rumbleOpen_[slot].load()) return;
    const auto packed = static_cast<std::uint16_t>((largeMotor << 8) | smallMotor);
    if (lastRumble_[slot].exchange(packed) == packed) return;  // ViGEm repeats values: never flood the control queue
    std::lock_guard lock(rumbleMu_);
    if (!rumbleHandler_) return;
    rumbleHandler_(net::GamepadRumbleMsg{static_cast<std::uint8_t>(slot), largeMotor, smallMotor});
    rumbleForwarded_.fetch_add(1, std::memory_order_relaxed);
}

void VirtualGamepadManager::CountMalformed() {
    std::lock_guard lock(mu_);
    ++counters_.received;
    ++counters_.rejected;
    ++counters_.rejectedInvalid;
}

VirtualGamepadManager::Result VirtualGamepadManager::Apply(const net::GamepadStateV2Msg& msg, GamepadGate gate, std::int64_t nowUs) {
    std::lock_guard lock(mu_);
    ++counters_.received;
    auto reject = [&](std::uint32_t& why, Result r) {
        ++counters_.rejected;
        ++why;
        return r;
    };
    if (msg.slot >= net::kMaxGamepadSlots) return reject(counters_.rejectedInvalid, Result::RejectedInvalid);
    const int s = msg.slot;
    // Token bucket per slot: a client polls at <= 250 Hz; anything faster is abuse and is dropped (not injected).
    if (tokenUs_[s] == 0) {
        tokens_[s] = kBurstPerSlot;
    } else if (nowUs > tokenUs_[s]) {
        tokens_[s] = std::min(kBurstPerSlot, tokens_[s] + (nowUs - tokenUs_[s]) * kMaxRatePerSlot / 1e6);
    }
    tokenUs_[s] = nowUs;
    if (tokens_[s] < 1.0) return reject(counters_.rejectedRate, Result::RejectedRate);
    tokens_[s] -= 1.0;
    if (gate != GamepadGate::Allowed) {
        NeutralizeLocked();
        return reject(counters_.rejectedGate, Result::RejectedGate);
    }
    if (!available_) return reject(counters_.rejectedUnavailable, Result::RejectedUnavailable);
    if (msg.seq != 0 && haveSeq_[s] && static_cast<std::int32_t>(msg.seq - lastSeq_[s]) <= 0) {
        return reject(counters_.rejectedStale, Result::RejectedStale);
    }
    if (msg.seq != 0) {
        lastSeq_[s] = msg.seq;
        haveSeq_[s] = true;
    }
    if (!msg.connected) {
        if (plugged_[s]) {
            rumbleOpen_[s] = false;
            (void)backend_->Update(s, GamepadReport{});
            backend_->Unplug(s);
            plugged_[s] = false;
            current_[s] = {};
            ++counters_.injected;
        }
        return Result::Unplugged;
    }
    if (!plugged_[s]) {
        if (!backend_->Plug(s)) return reject(counters_.rejectedUnavailable, Result::RejectedUnavailable);
        plugged_[s] = true;
        current_[s] = {};
    }
    const GamepadReport r = ToReport(msg);
    if (!backend_->Update(s, r)) return reject(counters_.rejectedUnavailable, Result::RejectedUnavailable);
    current_[s] = r;
    rumbleOpen_[s] = true;
    ++counters_.injected;
    return Result::Injected;
}

void VirtualGamepadManager::NeutralizeLocked() {
    bool any = false;
    for (int s = 0; s < 4; ++s) {
        const bool hadRumble = rumbleOpen_[s].exchange(false);
        if (!plugged_[s]) continue;
        if (!current_[s].IsNeutral()) {
            (void)backend_->Update(s, GamepadReport{});
            current_[s] = {};
            any = true;
        }
        const bool motorsOn = lastRumble_[s].exchange(0) != 0;
        if (hadRumble && motorsOn) {  // stop the client's motors too: the game cannot reach this controller any more
            std::lock_guard lock(rumbleMu_);
            if (rumbleHandler_) rumbleHandler_(net::GamepadRumbleMsg{static_cast<std::uint8_t>(s), 0, 0});
        }
    }
    if (any) ++counters_.neutralizations;
}

void VirtualGamepadManager::UnplugLocked() {
    NeutralizeLocked();
    for (int s = 0; s < 4; ++s) {
        if (plugged_[s] && backend_) backend_->Unplug(s);
        plugged_[s] = false;
        current_[s] = {};
        haveSeq_[s] = false;
        tokenUs_[s] = 0;
    }
}

void VirtualGamepadManager::NeutralizeAll() {
    std::lock_guard lock(mu_);
    NeutralizeLocked();
}

void VirtualGamepadManager::UnplugAll() {
    std::lock_guard lock(mu_);
    UnplugLocked();
}

void VirtualGamepadManager::ResetCounters() {
    std::lock_guard lock(mu_);
    counters_ = {};
    rumbleForwarded_ = 0;
    for (int s = 0; s < 4; ++s) {
        haveSeq_[s] = false;
        tokenUs_[s] = 0;
    }
}

GamepadCounters VirtualGamepadManager::Counters() const {
    std::lock_guard lock(mu_);
    GamepadCounters c = counters_;
    c.connectedSlots = 0;
    for (int s = 0; s < 4; ++s) {
        if (plugged_[s]) c.connectedSlots |= static_cast<std::uint8_t>(1u << s);
    }
    c.rumbleForwarded = rumbleForwarded_.load();
    return c;
}

bool VirtualGamepadManager::BackendAvailable() const {
    std::lock_guard lock(mu_);
    return available_;
}

std::string VirtualGamepadManager::BackendStatus() const {
    std::lock_guard lock(mu_);
    return backend_ ? backend_->Status() : "no backend";
}

net::GamepadHostStatusMsg VirtualGamepadManager::HostStatus(GamepadGate gate) const {
    const GamepadCounters c = Counters();
    net::GamepadHostStatusMsg m;
    const bool avail = BackendAvailable();
    m.backend = !avail ? net::GamepadBackendState::Unavailable
                       : (gate == GamepadGate::Allowed ? net::GamepadBackendState::Ready : net::GamepadBackendState::Disabled);
    m.connectedSlots = c.connectedSlots;
    m.received = c.received;
    m.injected = c.injected;
    m.rejected = c.rejected;
    return m;
}

}  // namespace orbit::input
