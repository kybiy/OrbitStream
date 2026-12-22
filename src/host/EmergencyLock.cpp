#include "host/EmergencyLock.h"

#include "core/Log.h"

namespace orbit::host {

namespace {

class Win32HotkeyRegistrar final : public IHotkeyRegistrar {
public:
    explicit Win32HotkeyRegistrar(HWND window) : window_(window) {}
    bool Register(int id, UINT modifiers, UINT vk) override { return ::RegisterHotKey(window_, id, modifiers, vk) != FALSE; }
    void Unregister(int id) override { ::UnregisterHotKey(window_, id); }

private:
    HWND window_;
};

}  // namespace

std::unique_ptr<IHotkeyRegistrar> CreateWin32HotkeyRegistrar(HWND window) { return std::make_unique<Win32HotkeyRegistrar>(window); }

void EmergencyLock::Attach(std::unique_ptr<IHotkeyRegistrar> registrar, std::uint8_t extra) {
    Detach();
    registrar_ = std::move(registrar);
    extra_ = extra;
    RegisterMissing();
}

void EmergencyLock::SetExtraShortcut(std::uint8_t extra) {
    if (extra != extra_ && extraOk_) {
        registrar_->Unregister(kHotkeyExtra);
        extraOk_ = false;
    }
    extra_ = extra;
    RegisterMissing();
}

void EmergencyLock::RegisterMissing() {
    if (!registrar_) return;
    if (!mainOk_) {
        mainOk_ = registrar_->Register(kHotkeyMain, MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT, VK_F12);
        if (mainOk_) ORBIT_LOG_INFO("input", "emergency lock shortcut registered: Ctrl+Shift+F12");
        else ORBIT_LOG_WARN("input", "emergency lock shortcut Ctrl+Shift+F12 is in use by another program");
    }
    if (extra_ < 2 && !extraOk_) {
        extraOk_ = registrar_->Register(kHotkeyExtra, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, extra_ == 1 ? VK_F11 : VK_F12);
        if (!extraOk_) ORBIT_LOG_WARN("input", "additional emergency lock shortcut Ctrl+Alt+{} is in use by another program", extra_ == 1 ? "F11" : "F12");
    }
}

void EmergencyLock::Detach() {
    if (!registrar_) return;
    if (mainOk_) registrar_->Unregister(kHotkeyMain);
    if (extraOk_) registrar_->Unregister(kHotkeyExtra);
    mainOk_ = extraOk_ = false;
    registrar_.reset();
}

bool EmergencyLock::OnHotkey(int id) {
    if (id != kHotkeyMain && id != kHotkeyExtra) return false;
    Toggle();
    return true;
}

bool EmergencyLock::OnKeyDown(UINT vk, bool ctrl, bool shift, bool alt, bool repeat) {
    const bool main = MainConflict() && ctrl && shift && !alt && vk == VK_F12;
    const bool extra = ExtraConflict() && ctrl && alt && !shift && vk == static_cast<UINT>(extra_ == 1 ? VK_F11 : VK_F12);
    if (!main && !extra) return false;
    if (!repeat) Toggle();
    return true;
}

void EmergencyLock::Set(bool locked) {
    if (locked != locked_) ORBIT_LOG_INFO("input", "emergency lock {}", locked ? "ON" : "OFF");
    locked_ = locked;
    if (onChanged_) onChanged_(locked);
}

}  // namespace orbit::host
