#pragma once
// R8.0: UI-free orchestration of a Direct-P2P connection (testable offline). One controller per attempt.
//   Host:   Begin -> STUN/open -> offer token (Mode A: shown to the user, Mode B: put in a room) -> wait for the answer
//           (SubmitAnswer / rendezvous poll) -> punch -> `onConnected(link)` (the caller serves the control stream).
//   Client: Begin(offer token | room) -> answer token (Mode A: shown to copy, Mode B: put in the room) -> punch ->
//           connected (the caller opens the control stream and runs the normal TLS + pairing client).
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "network/DirectP2p.h"
#include "network/RendezvousClient.h"

namespace orbit::net {

enum class DirectState : std::uint8_t { Idle, Preparing, WaitingPeer, Punching, Connected, Failed, Cancelled };

struct DirectView {
    DirectState state = DirectState::Idle;
    NatMapping nat = NatMapping::Unknown;
    std::string token;  // Host: offer token. Client: answer token (Mode A). Never a secret.
    std::string room;   // Mode B room code
    std::size_t payloadBudget = 0;  // 1164 / 1380 once connected
    std::string error;
    bool viaRendezvous = false;
    std::int64_t deadlineUs = 0;  // R8.1: when the current wait gives up (NowUs clock); 0 = no countdown
    bool service = false;         // R8.1 Host, Mode B: keeps the same room published until cancelled

    [[nodiscard]] int SecondsLeft(std::int64_t nowUs) const noexcept {
        return deadlineUs > nowUs ? static_cast<int>((deadlineUs - nowUs + 999'999) / 1'000'000) : 0;
    }
};

// R8.1 Client waits. Mode A: the user still has to carry the answer to the Host, so 5 minutes (STUN keepalives every
// 15 s hold the NAT mapping meanwhile). Mode B: the Host reads the answer by itself.
struct DirectClientOptions {
    int punchMs = 300'000;           // Mode A
    int rendezvousPunchMs = 60'000;  // Mode B: covers the propagation delay of the Worker's KV store
    int offerWaitMs = 10'000;        // Mode B: how long the room may stay empty (the Host is re-publishing)
    int offerPollMs = 1'000;
    std::string skipOffer;           // Mode B: the offer of the previous connection is single-use; wait for a newer one
};

// R8.1 Host, Mode B: one persistent room. The offer is published, refreshed before the Worker's 180 s TTL, replaced by
// a fresh link (new STUN probe) every `offerLifeMs` and again after each session, so a saved Client can always return.
struct DirectHostService {
    std::string room;
    std::function<bool()> sessionActive;          // the served session is still alive
    std::function<DirectLinkOptions()> options;   // tests; empty = real socket + default STUN
    int offerLifeMs = 600'000;
    int refreshMs = 120'000;
    int answerPollMs = 500;       // first 2 minutes of an offer, then slowPollMs (free-plan request budget)
    int slowPollMs = 2'000;
    int retryMs = 2'000;          // doubled up to 30 s while the rendezvous or the network is down
};

class DirectController {
public:
    using Connected = std::function<void(std::shared_ptr<DirectLink>)>;
    DirectController() = default;
    ~DirectController() { Cancel(); }
    DirectController(const DirectController&) = delete;
    DirectController& operator=(const DirectController&) = delete;

    // Host. `fingerprint` = the Host certificate SHA-256. rendezvousUrl empty -> Mode A.
    void BeginHost(std::array<std::uint8_t, 32> fingerprint, std::string rendezvousUrl, Connected onConnected, DirectLinkOptions opts = {},
                   int waitAnswerMs = 600'000);
    void SubmitAnswer(std::string token);  // Mode A (Host)
    // Client. `offerOrRoom`: an "OSO1-…" token, or (with rendezvousUrl) a room code.
    void BeginClient(std::string offerOrRoom, std::string rendezvousUrl, Connected onConnected, DirectLinkOptions opts = {},
                     DirectClientOptions waits = {});
    // R8.1 Mode B service (see DirectHostService). onConnected runs once per connection.
    void BeginHostService(std::array<std::uint8_t, 32> fingerprint, std::string rendezvousUrl, DirectHostService service, Connected onConnected);
    void Cancel();         // stops and joins
    void RequestCancel();  // R8.1: same without waiting (UI thread); the next Begin/Cancel joins
    [[nodiscard]] std::string LastOffer() const;  // R8.1 Client: the offer token this controller used last
    [[nodiscard]] DirectView View() const;
    [[nodiscard]] static std::string NatText(NatMapping m, bool pt);

private:
    void Fail(std::string why);
    void Set(const std::function<void(DirectView&)>& f);
    bool Sleep(std::stop_token st, int ms);  // false when cancelled
    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    DirectView view_;
    std::string pendingAnswer_, lastOffer_;
    std::atomic<bool> cancel_{false};
    std::jthread thread_;
};

}  // namespace orbit::net
