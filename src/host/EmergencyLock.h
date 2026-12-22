#pragma once

// R9.1: the one authoritative Emergency Lock state of the Host window. The menu button, the tray menu and the system-wide
// shortcut all change it here, with or without a session; the owner passes every change on to the session coordinator.
//
// Ctrl+Shift+F12 is registered for the whole life of the window. A second shortcut (the Ctrl+Alt+F12 / Ctrl+Alt+F11 of earlier
// versions) can be kept beside it. The remote side cannot press any of them: InputPolicy refuses these chords, and while the
// lock is on no remote key is injected at all.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>

namespace orbit::host {

class IHotkeyRegistrar {
public:
    virtual ~IHotkeyRegistrar() = default;
    virtual bool Register(int id, UINT modifiers, UINT vk) = 0;  // false: another program owns the shortcut
    virtual void Unregister(int id) = 0;
};
[[nodiscard]] std::unique_ptr<IHotkeyRegistrar> CreateWin32HotkeyRegistrar(HWND window);

class EmergencyLock {
public:
    static constexpr int kHotkeyMain = 1, kHotkeyExtra = 2;

    explicit EmergencyLock(std::function<void(bool locked)> onChanged) : onChanged_(std::move(onChanged)) {}
    ~EmergencyLock() { Detach(); }
    EmergencyLock(const EmergencyLock&) = delete;
    EmergencyLock& operator=(const EmergencyLock&) = delete;

    // extra: HostConfig::emergencyLockShortcut (0 = Ctrl+Alt+F12, 1 = Ctrl+Alt+F11, 2 = none). Safe to call again: only what is
    // missing or changed is registered.
    void Attach(std::unique_ptr<IHotkeyRegistrar> registrar, std::uint8_t extra);
    void SetExtraShortcut(std::uint8_t extra);
    void Detach();  // unregisters; the window must still exist

    bool OnHotkey(int id);  // WM_HOTKEY; true when it was one of ours
    // Focused WM_KEYDOWN / WM_SYSKEYDOWN: only for shortcuts Windows did not let us register.
    bool OnKeyDown(UINT vk, bool ctrl, bool shift, bool alt, bool repeat);

    void Set(bool locked);
    void Toggle() { Set(!locked_); }
    void Sync(bool locked) noexcept { locked_ = locked; }  // the session locked itself (lock-on-local mode)
    [[nodiscard]] bool Locked() const noexcept { return locked_; }
    [[nodiscard]] bool MainConflict() const noexcept { return registrar_ && !mainOk_; }
    [[nodiscard]] bool ExtraConflict() const noexcept { return registrar_ && extra_ < 2 && !extraOk_; }

private:
    void RegisterMissing();

    std::function<void(bool)> onChanged_;
    std::unique_ptr<IHotkeyRegistrar> registrar_;
    std::uint8_t extra_ = 2;
    bool mainOk_ = false, extraOk_ = false, locked_ = false;
};

}  // namespace orbit::host
