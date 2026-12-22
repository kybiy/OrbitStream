#pragma once
// R8.0 Mode B: optional HTTP rendezvous (a free Cloudflare Worker, see deploy/rendezvous-worker/) that only relays the
// two public tokens of Mode A between Host and Client so nobody copies and pastes. It never sees keys, passwords,
// pairing codes or media: tokens hold public UDP endpoints + a punch nonce, and every session still needs the Host's
// pinned TLS identity and OrbitStream pairing on the control stream. WinHTTP, http:// (tests) or https://.
#include <string>
#include <stop_token>
#include <string_view>

#include "core/Result.h"

namespace orbit::net {

class RendezvousClient {
public:
    explicit RendezvousClient(std::string baseUrl, int timeoutMs = 4000);
    [[nodiscard]] static std::string NewRoomCode(std::size_t length = 8);  // no ambiguous letters; 12 for the Host's persistent room
    [[nodiscard]] static bool ValidRoom(std::string_view room) noexcept;  // [A-Z0-9]{6,16}

    [[nodiscard]] Status PutOffer(std::string_view room, std::string_view token);
    [[nodiscard]] Result<std::string> GetOffer(std::string_view room);
    [[nodiscard]] Status PutAnswer(std::string_view room, std::string_view token);
    [[nodiscard]] Result<std::string> GetAnswer(std::string_view room);  // R8.1: one read; Unavailable = none yet
    // Polls every 500 ms until the answer exists or waitMs elapsed (Timeout).
    [[nodiscard]] Result<std::string> WaitAnswer(std::string_view room, int waitMs, std::stop_token stop = {});
    void Delete(std::string_view room) noexcept;  // best effort

private:
    struct Reply {
        int status = 0;
        std::string body;
    };
    [[nodiscard]] Result<Reply> Request(const wchar_t* verb, std::string_view path, std::string_view body);
    std::string base_;
    int timeoutMs_;
};

}  // namespace orbit::net
