#pragma once

#include <windows.h>

#include <cstdio>

namespace orbit::platform {

// Attaches GUI-subsystem executables (/SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup)
// to a parent console when invoked from a terminal, without ever spawning a
// flashing console window on Explorer double-click and without clobbering
// already-redirected stdout/stderr/stdin handles (pipes, files, CTest).
inline void SetupGuiProcessConsole(bool forceAllocConsole = false) noexcept {
    auto isRedirected = [](DWORD stdId) noexcept {
        const HANDLE h = ::GetStdHandle(stdId);
        return h != nullptr && h != INVALID_HANDLE_VALUE && ::GetFileType(h) != FILE_TYPE_UNKNOWN;
    };
    const bool inRedirected = isRedirected(STD_INPUT_HANDLE);
    const bool outRedirected = isRedirected(STD_OUTPUT_HANDLE);
    const bool errRedirected = isRedirected(STD_ERROR_HANDLE);

    bool hasConsole = (::AttachConsole(ATTACH_PARENT_PROCESS) != FALSE);
    if (!hasConsole && forceAllocConsole && !outRedirected) {
        hasConsole = (::AllocConsole() != FALSE);
    }
    if (!hasConsole) return;

    FILE* dummy = nullptr;
    if (!inRedirected) (void)::freopen_s(&dummy, "CONIN$", "r", stdin);
    if (!outRedirected) {
        (void)::freopen_s(&dummy, "CONOUT$", "w", stdout);
        ::setvbuf(stdout, nullptr, _IONBF, 0);
    }
    if (!errRedirected) {
        (void)::freopen_s(&dummy, "CONOUT$", "w", stderr);
        ::setvbuf(stderr, nullptr, _IONBF, 0);
    }
}

}  // namespace orbit::platform
