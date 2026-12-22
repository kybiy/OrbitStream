#include "network/DirectController.h"

#include <algorithm>

#include "core/Clock.h"
#include "core/Log.h"

namespace orbit::net {

std::string DirectController::NatText(NatMapping m, bool pt) {
    switch (m) {
        case NatMapping::EndpointIndependent: return pt ? "Cone NAT" : "Cone NAT";
        case NatMapping::EndpointDependent: return pt ? "NAT simétrico" : "Symmetric NAT";
        default: return pt ? "Desconhecido" : "Unknown";
    }
}

DirectView DirectController::View() const {
    std::lock_guard lock(mu_);
    return view_;
}

void DirectController::Set(const std::function<void(DirectView&)>& f) {
    std::lock_guard lock(mu_);
    f(view_);
}

void DirectController::Fail(std::string why) {
    ORBIT_LOG_WARN("p2p", "direct connection failed: {}", why);
    {
        std::lock_guard lock(mu_);
        view_.state = cancel_.load() ? DirectState::Cancelled : DirectState::Failed;
        view_.error = std::move(why);
        view_.deadlineUs = 0;
    }
    cv_.notify_all();
}

void DirectController::Cancel() {
    cancel_ = true;
    thread_.request_stop();
    cv_.notify_all();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
}

void DirectController::RequestCancel() {
    cancel_ = true;
    thread_.request_stop();
    {
        std::lock_guard lock(mu_);
        if (view_.state != DirectState::Idle && view_.state != DirectState::Failed) view_.state = DirectState::Cancelled;
        view_.deadlineUs = 0;
        view_.service = false;
    }
    cv_.notify_all();
}

std::string DirectController::LastOffer() const {
    std::lock_guard lock(mu_);
    return lastOffer_;
}

bool DirectController::Sleep(std::stop_token st, int ms) {
    std::unique_lock lock(mu_);
    (void)cv_.wait_for(lock, st, std::chrono::milliseconds(ms), [&] { return st.stop_requested(); });
    return !st.stop_requested();
}

void DirectController::SubmitAnswer(std::string token) {
    {
        std::lock_guard lock(mu_);
        pendingAnswer_ = std::move(token);
    }
    cv_.notify_all();
}

void DirectController::BeginHost(std::array<std::uint8_t, 32> fingerprint, std::string rendezvousUrl, Connected onConnected, DirectLinkOptions opts,
                                 int waitAnswerMs) {
    Cancel();
    cancel_ = false;
    {
        std::lock_guard lock(mu_);
        view_ = {};
        view_.state = DirectState::Preparing;
        view_.viaRendezvous = !rendezvousUrl.empty();
        pendingAnswer_.clear();
    }
    thread_ = std::jthread([this, fingerprint, rendezvousUrl = std::move(rendezvousUrl), onConnected = std::move(onConnected),
                            opts = std::move(opts), waitAnswerMs](std::stop_token st) mutable {
        auto link = DirectLink::Open(PunchRole::Host, std::move(opts));
        if (!link) return Fail("Não foi possível abrir o UDP P2P: " + link.error().message);
        const auto offer = (*link)->MakeOffer(fingerprint);
        const std::string token = EncodeOfferToken(offer);
        RendezvousClient rdv(rendezvousUrl);
        std::string room;
        if (!rendezvousUrl.empty()) {
            room = RendezvousClient::NewRoomCode();
            if (auto s = rdv.PutOffer(room, token); !s) return Fail("Rendezvous indisponível: " + s.error().message);
        }
        Set([&](DirectView& v) {
            v.state = DirectState::WaitingPeer;
            v.nat = (*link)->Nat().mapping;
            v.token = token;
            v.room = room;
            v.deadlineUs = NowUs() + static_cast<std::int64_t>(waitAnswerMs) * 1000;
        });
        std::string answerTxt;
        if (!rendezvousUrl.empty()) {
            auto a = rdv.WaitAnswer(room, waitAnswerMs, st);
            rdv.Delete(room);
            if (!a) return Fail("Sem resposta do Cliente: " + a.error().message);
            answerTxt = *a;
        } else {
            std::unique_lock lock(mu_);
            if (!cv_.wait_for(lock, st, std::chrono::milliseconds(waitAnswerMs), [&] { return !pendingAnswer_.empty(); })) {
                lock.unlock();
                return Fail(st.stop_requested() ? "Cancelado" : "Tempo esgotado esperando a resposta do Cliente");
            }
            answerTxt = pendingAnswer_;
        }
        auto answer = DecodeAnswerToken(answerTxt);
        if (!answer) return Fail("Resposta inválida: " + answer.error().message);
        if (auto s = (*link)->AcceptAnswer(*answer); !s) return Fail(s.error().message);
        Set([](DirectView& v) {
            v.state = DirectState::Punching;
            v.deadlineUs = 0;
        });
        if (auto s = (*link)->Connect(10'000, st); !s) return Fail("Não foi possível abrir o caminho direto: " + s.error().message);
        if (onConnected) onConnected(*link);
        Set([&](DirectView& v) {
            v.state = DirectState::Connected;
            v.payloadBudget = (*link)->PayloadBudget();
        });
    });
}

void DirectController::BeginHostService(std::array<std::uint8_t, 32> fingerprint, std::string rendezvousUrl, DirectHostService service,
                                        Connected onConnected) {
    Cancel();
    cancel_ = false;
    {
        std::lock_guard lock(mu_);
        view_ = {};
        view_.state = DirectState::Preparing;
        view_.viaRendezvous = true;
        view_.service = true;
        view_.room = service.room;
        pendingAnswer_.clear();
    }
    thread_ = std::jthread([this, fingerprint, url = std::move(rendezvousUrl), sv = std::move(service), onConnected = std::move(onConnected)](std::stop_token st) {
        RendezvousClient rdv(url);
        // The Worker refuses a second offer in a busy room on older deployments: clear it once and retry
        // (its KV store takes one write per key per second).
        auto publish = [&](const std::string& token) -> Status {
            auto s = rdv.PutOffer(sv.room, token);
            if (s || st.stop_requested() || s.error().code != ErrorCode::Unavailable) return s;
            rdv.Delete(sv.room);
            if (!Sleep(st, 1100)) return s;
            return rdv.PutOffer(sv.room, token);
        };
        int retry = sv.retryMs;
        auto trouble = [&](std::string why) {
            ORBIT_LOG_WARN("p2p", "rendezvous service: {} (next try in {} ms)", why, retry);
            Set([&](DirectView& v) {
                if (st.stop_requested()) return;
                v.state = DirectState::Preparing;
                v.error = std::move(why);
                v.deadlineUs = 0;
            });
            (void)Sleep(st, retry);
            retry = std::min(retry * 2, 30'000);
        };
        while (!st.stop_requested()) {
            auto link = DirectLink::Open(PunchRole::Host, sv.options ? sv.options() : DirectLinkOptions{});
            if (!link) {
                trouble("Sem caminho UDP: " + link.error().message);
                continue;
            }
            const std::string token = EncodeOfferToken((*link)->MakeOffer(fingerprint));
            if (auto s = publish(token); !s) {
                trouble("Rendezvous indisponível: " + s.error().message);
                continue;
            }
            Set([&](DirectView& v) {
                if (st.stop_requested()) return;
                v.state = DirectState::WaitingPeer;
                v.nat = (*link)->Nat().mapping;
                v.token = token;
                v.error.clear();
                v.payloadBudget = 0;
            });
            const std::int64_t born = NowUs(), end = born + static_cast<std::int64_t>(sv.offerLifeMs) * 1000;
            std::int64_t refreshAt = born + static_cast<std::int64_t>(sv.refreshMs) * 1000;
            bool answered = false;
            std::string failure;
            while (!st.stop_requested() && NowUs() < end) {
                if (auto a = rdv.GetAnswer(sv.room)) {
                    // An answer to a previous offer (delayed store) carries another nonce tag: ignored, keep waiting.
                    if (auto d = DecodeAnswerToken(*a); d && (*link)->AcceptAnswer(*d)) {
                        answered = true;
                        break;
                    }
                } else if (a.error().code != ErrorCode::Unavailable) {
                    failure = "Rendezvous indisponível: " + a.error().message;
                    break;
                }
                if (NowUs() >= refreshAt) {
                    if (auto s = publish(token); !s) {
                        failure = "Rendezvous indisponível: " + s.error().message;
                        break;
                    }
                    refreshAt = NowUs() + static_cast<std::int64_t>(sv.refreshMs) * 1000;
                }
                (void)Sleep(st, NowUs() - born < 120'000'000 ? sv.answerPollMs : sv.slowPollMs);
            }
            if (st.stop_requested()) break;
            if (!failure.empty()) {
                trouble(std::move(failure));
                continue;
            }
            retry = sv.retryMs;
            if (!answered) continue;  // the offer grew old: fresh socket, fresh STUN mapping, same room
            rdv.Delete(sv.room);
            Set([&](DirectView& v) { if (!st.stop_requested()) v.state = DirectState::Punching; });
            if (auto s = (*link)->Connect(15'000, st); !s) {
                ORBIT_LOG_WARN("p2p", "rendezvous service: path not opened: {}", s.error().message);
                continue;
            }
            if (onConnected) onConnected(*link);
            Set([&](DirectView& v) {
                if (st.stop_requested()) return;
                v.state = DirectState::Connected;
                v.payloadBudget = (*link)->PayloadBudget();
            });
            while (sv.sessionActive && sv.sessionActive() && Sleep(st, 200)) {
            }
            if (st.stop_requested()) break;  // the live session keeps its own reference to the link
            (*link)->Close();
            ORBIT_LOG_INFO("p2p", "direct session over; publishing a fresh offer in the same room");
        }
        rdv.Delete(sv.room);
        Set([](DirectView& v) {
            v.state = DirectState::Cancelled;
            v.service = false;
        });
    });
}

void DirectController::BeginClient(std::string offerOrRoom, std::string rendezvousUrl, Connected onConnected, DirectLinkOptions opts, DirectClientOptions waits) {
    Cancel();
    cancel_ = false;
    {
        std::lock_guard lock(mu_);
        view_ = {};
        view_.state = DirectState::Preparing;
        view_.viaRendezvous = !rendezvousUrl.empty();
    }
    thread_ = std::jthread([this, offerOrRoom = std::move(offerOrRoom), rendezvousUrl = std::move(rendezvousUrl), onConnected = std::move(onConnected),
                            opts = std::move(opts), waits = std::move(waits)](std::stop_token st) mutable {
        const bool modeB = !rendezvousUrl.empty();
        RendezvousClient rdv(rendezvousUrl);
        std::string offerTxt = offerOrRoom, skip = waits.skipOffer;
        if (modeB && !RendezvousClient::ValidRoom(offerOrRoom)) return Fail("Código da sala inválido");
        for (int round = 0;; ++round) {
            if (modeB) {
                const std::int64_t until = NowUs() + static_cast<std::int64_t>(waits.offerWaitMs) * 1000;
                Set([&](DirectView& v) {
                    v.state = DirectState::Preparing;
                    v.deadlineUs = until;
                });
                for (;;) {
                    auto o = rdv.GetOffer(offerOrRoom);
                    if (st.stop_requested()) return Fail("Cancelado");
                    if (o && *o != skip) {
                        offerTxt = *o;
                        break;
                    }
                    if (NowUs() >= until) return Fail(o ? "O Host ainda não publicou uma oferta nova" : "Sala não encontrada: " + o.error().message);
                    if (!Sleep(st, waits.offerPollMs)) return Fail("Cancelado");
                }
            }
            auto offer = DecodeOfferToken(offerTxt);
            if (!offer) return Fail("Código P2P inválido: " + offer.error().message);
            {
                std::lock_guard lock(mu_);
                lastOffer_ = offerTxt;
            }
            auto link = DirectLink::Open(PunchRole::Client, opts);
            if (!link) return Fail("Não foi possível abrir o UDP P2P: " + link.error().message);
            if (st.stop_requested()) return Fail("Cancelado");
            auto answer = (*link)->AcceptOffer(*offer);
            if (!answer) return Fail(answer.error().message);
            const std::string answerTok = EncodeAnswerToken(*answer);
            if (modeB) {
                if (auto s = rdv.PutAnswer(offerOrRoom, answerTok); !s) return Fail("Rendezvous indisponível: " + s.error().message);
            }
            const int punchMs = modeB ? waits.rendezvousPunchMs : waits.punchMs;
            Set([&](DirectView& v) {
                v.state = DirectState::Punching;
                v.nat = (*link)->Nat().mapping;
                v.token = answerTok;  // Mode A: the user copies this to the Host
                v.room = modeB ? offerOrRoom : std::string{};
                v.deadlineUs = NowUs() + static_cast<std::int64_t>(punchMs) * 1000;
            });
            // Mode B: the store may have served an offer the Host already replaced. While punching, watch the room; a
            // different offer means ours is dead, so start again with that one instead of waiting for the timeout.
            std::stop_source roundStop;
            std::stop_callback link1(st, [&roundStop] { roundStop.request_stop(); });
            std::atomic<bool> replaced{false};
            std::jthread watch;
            if (modeB && round < 2) {
                watch = std::jthread([&, url = rendezvousUrl, room = offerOrRoom](std::stop_token ws) {
                    RendezvousClient w(url);
                    while (!ws.stop_requested()) {
                        for (int i = 0; i < 30 && !ws.stop_requested(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        if (ws.stop_requested()) return;
                        auto now = w.GetOffer(room);
                        if (now && *now != offerTxt && !ws.stop_requested()) {
                            replaced = true;
                            roundStop.request_stop();
                            return;
                        }
                    }
                });
            }
            auto s = (*link)->Connect(punchMs, roundStop.get_token());
            watch = {};  // stop and join
            if (!s) {
                if (replaced.load() && !st.stop_requested()) {
                    skip = offerTxt;
                    continue;
                }
                return Fail(st.stop_requested() ? std::string("Cancelado") : "Não foi possível abrir o caminho direto: " + s.error().message);
            }
            if (onConnected) onConnected(*link);  // before the state: whoever sees Connected must find the link
            Set([&](DirectView& v) {
                v.state = DirectState::Connected;
                v.payloadBudget = (*link)->PayloadBudget();
                v.deadlineUs = 0;
            });
            return;
        }
    });
}

}  // namespace orbit::net
