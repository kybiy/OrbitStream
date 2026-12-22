#include "network/RendezvousClient.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <chrono>
#include <thread>
#include <vector>

#include "security/Crypto.h"

namespace orbit::net {
namespace {

struct Handle {
    HINTERNET h = nullptr;
    explicit Handle(HINTERNET x = nullptr) : h(x) {}
    ~Handle() {
        if (h) ::WinHttpCloseHandle(h);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return h != nullptr; }
};

std::wstring Widen(std::string_view s) { return std::wstring(s.begin(), s.end()); }

}  // namespace

RendezvousClient::RendezvousClient(std::string baseUrl, int timeoutMs) : base_(std::move(baseUrl)), timeoutMs_(timeoutMs) {
    while (!base_.empty() && base_.back() == '/') base_.pop_back();
}

bool RendezvousClient::ValidRoom(std::string_view r) noexcept {
    if (r.size() < 6 || r.size() > 16) return false;
    for (char c : r) {
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
    }
    return true;
}

std::string RendezvousClient::NewRoomCode(std::size_t length) {
    constexpr char kAlphabet[] = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";  // 31 symbols, no 0/O/1/I/L
    std::vector<std::uint8_t> r(std::clamp<std::size_t>(length, 6, 16));
    (void)security::RandomBytes(r);
    std::string s;
    for (auto b : r) s.push_back(kAlphabet[b % 31]);
    return s;
}

Result<RendezvousClient::Reply> RendezvousClient::Request(const wchar_t* verb, std::string_view path, std::string_view body) {
    const std::wstring url = Widen(base_) + Widen(path);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, urlPath[512]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = urlPath;
    uc.dwUrlPathLength = 512;
    if (!::WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return MakeError(ErrorCode::InvalidArgument, "invalid rendezvous URL");
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    if (!https && uc.nScheme != INTERNET_SCHEME_HTTP) return MakeError(ErrorCode::InvalidArgument, "rendezvous URL must be http(s)");
    Handle session(::WinHttpOpen(L"OrbitStream-P2P/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return MakeError(ErrorCode::IoError, "WinHttpOpen failed", static_cast<long>(::GetLastError()));
    ::WinHttpSetTimeouts(session.h, timeoutMs_, timeoutMs_, timeoutMs_, timeoutMs_);
    Handle conn(::WinHttpConnect(session.h, host, uc.nPort, 0));
    if (!conn) return MakeError(ErrorCode::IoError, "WinHttpConnect failed", static_cast<long>(::GetLastError()));
    Handle req(::WinHttpOpenRequest(conn.h, verb, urlPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0));
    if (!req) return MakeError(ErrorCode::IoError, "WinHttpOpenRequest failed", static_cast<long>(::GetLastError()));
    static const wchar_t kHdr[] = L"Content-Type: text/plain\r\n";
    if (!::WinHttpSendRequest(req.h, kHdr, static_cast<DWORD>(-1), const_cast<char*>(body.data()), static_cast<DWORD>(body.size()),
                              static_cast<DWORD>(body.size()), 0) ||
        !::WinHttpReceiveResponse(req.h, nullptr)) {
        const auto e = ::GetLastError();
        return MakeError(e == ERROR_WINHTTP_TIMEOUT ? ErrorCode::Timeout : ErrorCode::IoError, "rendezvous request failed", static_cast<long>(e));
    }
    Reply r;
    DWORD code = 0, sz = sizeof(code);
    ::WinHttpQueryHeaders(req.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
    r.status = static_cast<int>(code);
    for (;;) {
        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(req.h, &avail) || avail == 0) break;
        std::string chunk(avail, '\0');
        DWORD got = 0;
        if (!::WinHttpReadData(req.h, chunk.data(), avail, &got) || got == 0) break;
        r.body.append(chunk.data(), got);
        if (r.body.size() > 4096) return MakeError(ErrorCode::ProtocolError, "rendezvous reply too large");
    }
    return r;
}

Status RendezvousClient::PutOffer(std::string_view room, std::string_view token) {
    if (!ValidRoom(room)) return MakeError(ErrorCode::InvalidArgument, "invalid room code");
    auto r = Request(L"PUT", "/r/" + std::string(room), token);
    if (!r) return std::unexpected(r.error());
    return r->status == 200 || r->status == 201 ? Ok() : Status(MakeError(ErrorCode::Unavailable, "rendezvous refused the offer (HTTP " + std::to_string(r->status) + ")"));
}

Result<std::string> RendezvousClient::GetOffer(std::string_view room) {
    if (!ValidRoom(room)) return MakeError(ErrorCode::InvalidArgument, "invalid room code");
    auto r = Request(L"GET", "/r/" + std::string(room), {});
    if (!r) return std::unexpected(r.error());
    if (r->status == 404) return MakeError(ErrorCode::Unavailable, "room not found or expired");
    if (r->status != 200) return MakeError(ErrorCode::Unavailable, "rendezvous error (HTTP " + std::to_string(r->status) + ")");
    return r->body;
}

Status RendezvousClient::PutAnswer(std::string_view room, std::string_view token) {
    if (!ValidRoom(room)) return MakeError(ErrorCode::InvalidArgument, "invalid room code");
    auto r = Request(L"PUT", "/r/" + std::string(room) + "/answer", token);
    if (!r) return std::unexpected(r.error());
    return r->status == 200 || r->status == 201 ? Ok() : Status(MakeError(ErrorCode::Unavailable, "rendezvous refused the answer (HTTP " + std::to_string(r->status) + ")"));
}

Result<std::string> RendezvousClient::GetAnswer(std::string_view room) {
    if (!ValidRoom(room)) return MakeError(ErrorCode::InvalidArgument, "invalid room code");
    auto r = Request(L"GET", "/r/" + std::string(room) + "/answer", {});
    if (!r) return std::unexpected(r.error());
    if (r->status == 404) return MakeError(ErrorCode::Unavailable, "no answer yet");
    if (r->status != 200) return MakeError(ErrorCode::IoError, "rendezvous error (HTTP " + std::to_string(r->status) + ")");
    return r->body;
}

Result<std::string> RendezvousClient::WaitAnswer(std::string_view room, int waitMs, std::stop_token stop) {
    if (!ValidRoom(room)) return MakeError(ErrorCode::InvalidArgument, "invalid room code");
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    while (!stop.stop_requested()) {
        auto r = Request(L"GET", "/r/" + std::string(room) + "/answer", {});
        if (!r) return std::unexpected(r.error());
        if (r->status == 200) return r->body;
        if (r->status != 404) return MakeError(ErrorCode::Unavailable, "rendezvous error (HTTP " + std::to_string(r->status) + ")");
        if (std::chrono::steady_clock::now() >= end) return MakeError(ErrorCode::Timeout, "no answer arrived in time");
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return MakeError(ErrorCode::Cancelled, "cancelled", 0);
}

void RendezvousClient::Delete(std::string_view room) noexcept {
    if (!ValidRoom(room)) return;
    (void)Request(L"DELETE", "/r/" + std::string(room), {});
}

}  // namespace orbit::net
