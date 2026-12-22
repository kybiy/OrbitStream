#pragma once
// The rendezvous Worker's semantics on 127.0.0.1 (never the internet). R8.0, shared since R8.1.
#include <winsock2.h>

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace orbit::testing {

class MockRendezvous {
public:
    MockRendezvous() {
        s_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        int len = sizeof(a);
        ::getsockname(s_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ntohs(a.sin_port);
        ::listen(s_, 8);
        th_ = std::jthread([this](std::stop_token st) {
            while (!st.stop_requested()) {
                fd_set rs;
                FD_ZERO(&rs);
                FD_SET(s_, &rs);
                timeval tv{0, 50'000};
                if (::select(0, &rs, nullptr, nullptr, &tv) <= 0) continue;
                SOCKET c = ::accept(s_, nullptr, nullptr);
                if (c != INVALID_SOCKET) Serve(c);
            }
        });
    }
    ~MockRendezvous() {
        th_.request_stop();
        th_.join();
        ::closesocket(s_);
    }
    [[nodiscard]] std::string Url() const { return "http://127.0.0.1:" + std::to_string(port_); }
    std::atomic<int> puts{0}, gets{0};
    std::atomic<bool> refuseBusyRoom{false};  // the R8.0 Worker: HTTP 409 when the room already holds an offer
    std::atomic<bool> down{false};            // HTTP 503 for everything
    void Preload(const std::string& key, const std::string& value) {
        std::lock_guard lock(mu_);
        kv_[key] = value;
    }
    [[nodiscard]] std::string Value(const std::string& key) {
        std::lock_guard lock(mu_);
        const auto it = kv_.find(key);
        return it == kv_.end() ? std::string{} : it->second;
    }

private:
    void Serve(SOCKET c) {
        std::string req;
        char buf[2048];
        timeval tv{2, 0};
        ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        for (;;) {
            const int n = ::recv(c, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<std::size_t>(n));
            const auto he = req.find("\r\n\r\n");
            if (he == std::string::npos) continue;
            std::size_t cl = 0;
            if (auto p = req.find("Content-Length: "); p != std::string::npos) cl = std::stoul(req.substr(p + 16));
            if (req.size() >= he + 4 + cl) break;
        }
        const auto sp1 = req.find(' '), sp2 = req.find(' ', sp1 + 1);
        const std::string verb = req.substr(0, sp1), path = req.substr(sp1 + 1, sp2 - sp1 - 1);
        const auto he = req.find("\r\n\r\n");
        const std::string body = he == std::string::npos ? "" : req.substr(he + 4);
        int status = 404;
        std::string out = "empty";
        if (down.load()) {
            status = 503;
        } else if (path.rfind("/r/", 0) == 0) {
            std::lock_guard lock(mu_);
            const std::string key = path.substr(3);
            if (verb == "PUT") {
                ++puts;
                const bool ans = key.size() > 7 && key.ends_with("/answer");
                if (!ans && refuseBusyRoom.load() && kv_.contains(key)) {
                    status = 409;
                    out = "room busy";
                } else if ((ans && body.rfind("OSA1-", 0) == 0) || (!ans && body.rfind("OSO1-", 0) == 0)) {
                    kv_[key] = body;
                    status = 200;
                    out = "ok";
                } else {
                    status = 400;
                    out = "bad token";
                }
            } else if (verb == "GET") {
                ++gets;
                if (auto it = kv_.find(key); it != kv_.end()) {
                    status = 200;
                    out = it->second;
                }
            } else if (verb == "DELETE") {
                kv_.erase(key);
                kv_.erase(key + "/answer");
                status = 200;
                out = "ok";
            }
        }
        const std::string resp = "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Length: " + std::to_string(out.size()) +
                                 "\r\nConnection: close\r\nContent-Type: text/plain\r\n\r\n" + out;
        ::send(c, resp.data(), static_cast<int>(resp.size()), 0);
        ::closesocket(c);
    }
    SOCKET s_ = INVALID_SOCKET;
    std::uint16_t port_ = 0;
    std::mutex mu_;
    std::map<std::string, std::string> kv_;
    std::jthread th_;
};

}  // namespace orbit::testing
