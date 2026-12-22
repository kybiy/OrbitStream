#pragma once

#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include "core/Result.h"

namespace orbit::platform {

template <class T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

[[nodiscard]] std::string FormatHresult(HRESULT hr);
[[nodiscard]] std::string WideToUtf8(std::wstring_view wide);
[[nodiscard]] std::wstring Utf8ToWide(std::string_view utf8);

// Builds an Error from a failed HRESULT, mapping well-known device/duplication
// codes to the matching ErrorCode so callers can recover appropriately.
[[nodiscard]] Error HrError(HRESULT hr, std::string_view what);
[[nodiscard]] inline std::unexpected<Error> HrFail(HRESULT hr, std::string_view what) {
    return std::unexpected(HrError(hr, what));
}

#define ORBIT_HR(expr, what)                                       \
    do {                                                           \
        const HRESULT orbit_hr_ = (expr);                          \
        if (FAILED(orbit_hr_)) return ::orbit::platform::HrFail(orbit_hr_, what); \
    } while (0)

// RAII owner for kernel HANDLEs.
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle_(h) {}
    ~UniqueHandle() { Reset(); }
    UniqueHandle(UniqueHandle&& o) noexcept : handle_(std::exchange(o.handle_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& o) noexcept {
        if (this != &o) Reset(std::exchange(o.handle_, nullptr));
        return *this;
    }
    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    void Reset(HANDLE h = nullptr) noexcept {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) ::CloseHandle(handle_);
        handle_ = h;
    }
    [[nodiscard]] HANDLE Get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept { return handle_ && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = nullptr;
};

// RAII COM apartment initialisation for the calling thread.
class ComScope {
public:
    explicit ComScope(DWORD model = COINIT_MULTITHREADED) noexcept;
    ~ComScope();
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
    [[nodiscard]] bool Ok() const noexcept { return SUCCEEDED(hr_); }

private:
    HRESULT hr_;
};

// %LOCALAPPDATA%\OrbitStream (created on demand). Never GameOrbit's directory.
[[nodiscard]] Result<std::filesystem::path> AppDataDirectory();

// Sleeps until an absolute steady-clock deadline using a high-resolution
// waitable timer (no global timeBeginPeriod change).
class PrecisionSleeper {
public:
    PrecisionSleeper();
    void SleepUntilUs(std::int64_t deadlineUs);

private:
    UniqueHandle timer_;
};

void SetCurrentThreadName(std::wstring_view name);

}  // namespace orbit::platform
