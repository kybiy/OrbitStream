#include "platform/Win32.h"

#include <dxgi1_2.h>
#include <shlobj.h>
#include <d3d11.h>

#include <format>

#include "core/Clock.h"

namespace orbit::platform {

std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

std::string FormatHresult(HRESULT hr) {
    wchar_t* buffer = nullptr;
    const DWORD len = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
        static_cast<DWORD>(hr), MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text;
    if (len && buffer) {
        text = WideToUtf8(std::wstring_view(buffer, len));
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) text.pop_back();
    }
    if (buffer) ::LocalFree(buffer);
    return text.empty() ? std::format("HRESULT 0x{:08X}", static_cast<unsigned long>(hr)) : text;
}

Error HrError(HRESULT hr, std::string_view what) {
    ErrorCode code = ErrorCode::Internal;
    switch (hr) {
        case DXGI_ERROR_ACCESS_LOST: code = ErrorCode::AccessLost; break;
        case DXGI_ERROR_WAIT_TIMEOUT: code = ErrorCode::Timeout; break;
        case DXGI_ERROR_DEVICE_REMOVED:
        case DXGI_ERROR_DEVICE_RESET:
        case DXGI_ERROR_DEVICE_HUNG: code = ErrorCode::DeviceLost; break;
        case DXGI_ERROR_UNSUPPORTED:
        case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE:
        case E_NOTIMPL: code = ErrorCode::NotSupported; break;
        case DXGI_ERROR_SESSION_DISCONNECTED:
        case E_ACCESSDENIED: code = ErrorCode::Unavailable; break;
        case E_INVALIDARG: code = ErrorCode::InvalidArgument; break;
        case E_OUTOFMEMORY: code = ErrorCode::ResourceExhausted; break;
        default: break;
    }
    return Error{code, std::format("{} failed: {}", what, FormatHresult(hr)), static_cast<long>(hr)};
}

ComScope::ComScope(DWORD model) noexcept : hr_(::CoInitializeEx(nullptr, model)) {}
ComScope::~ComScope() {
    if (SUCCEEDED(hr_)) ::CoUninitialize();
}

Result<std::filesystem::path> AppDataDirectory() {
    // Opt-in override for isolated tests and portable use: an absolute folder in
    // ORBITSTREAM_DATA_DIR replaces %LOCALAPPDATA%\OrbitStream. Unset = normal behaviour.
    wchar_t over[MAX_PATH]{};
    if (const DWORD n = ::GetEnvironmentVariableW(L"ORBITSTREAM_DATA_DIR", over, MAX_PATH); n > 0 && n < MAX_PATH) {
        const std::filesystem::path d(std::wstring(over, n));
        if (d.is_absolute()) {
            std::error_code oec;
            std::filesystem::create_directories(d / L"logs", oec);
            if (!oec) return d;
            return MakeError(ErrorCode::IoError, std::format("cannot create '{}': {}", d.string(), oec.message()));
        }
    }
    PWSTR raw = nullptr;
    const HRESULT hr = ::SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &raw);
    if (FAILED(hr)) {
        if (raw) ::CoTaskMemFree(raw);
        return HrFail(hr, "SHGetKnownFolderPath(LocalAppData)");
    }
    std::filesystem::path dir = std::filesystem::path(raw) / L"OrbitStream";
    ::CoTaskMemFree(raw);
    std::error_code ec;
    std::filesystem::create_directories(dir / L"logs", ec);
    if (ec) return MakeError(ErrorCode::IoError, std::format("cannot create '{}': {}", dir.string(), ec.message()));
    return dir;
}

PrecisionSleeper::PrecisionSleeper()
    : timer_(::CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {}

void PrecisionSleeper::SleepUntilUs(std::int64_t deadlineUs) {
    const std::int64_t remaining = deadlineUs - NowUs();
    if (remaining <= 0) return;
    if (!timer_) {
        ::Sleep(static_cast<DWORD>(remaining / 1000));
        return;
    }
    LARGE_INTEGER due{};
    due.QuadPart = -remaining * 10;  // relative, 100 ns units
    if (::SetWaitableTimerEx(timer_.Get(), &due, 0, nullptr, nullptr, nullptr, 0)) {
        ::WaitForSingleObject(timer_.Get(), INFINITE);
    }
}

void SetCurrentThreadName(std::wstring_view name) {
    ::SetThreadDescription(::GetCurrentThread(), std::wstring(name).c_str());
}

}  // namespace orbit::platform
