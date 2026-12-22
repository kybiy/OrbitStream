#pragma once

// Pure (no windows.h) client-side input helpers, unit-tested:
//  * builds protocol-v2 scan-code key events from WM_KEYDOWN/WM_KEYUP lParam, so keys are
//    layout independent on the host (W stays the "W position" on AZERTY/ABNT2 etc.);
//  * tracks what the client has pressed so it can release everything when the stream
//    loses focus, pauses or disconnects (no stuck keys / buttons on the host).

#include <cstdint>
#include <optional>
#include <set>
#include <vector>

#include "network/Protocol.h"

namespace orbit::input {

// lParam bits of WM_KEYDOWN/WM_KEYUP: 16..23 scan code, 24 extended-key flag.
[[nodiscard]] inline std::optional<net::InputEventMsg> MakeKeyEvent(bool down, std::uint32_t vk, std::uint32_t lparam) {
    const std::uint32_t scan = (lparam >> 16) & 0xFFu;
    const bool extended = ((lparam >> 24) & 1u) != 0;
    if (scan != 0) {
        return net::InputEventMsg{net::kInputKeyScan, scan | (extended ? net::kScanExtended : 0u), 0, 0,
                                  static_cast<std::uint8_t>(down ? 1 : 0)};
    }
    // Injected / synthetic keys without a scan code: fall back to the virtual key.
    if (vk == 0 || vk >= 256) return std::nullopt;
    return net::InputEventMsg{net::kInputKeyVk, vk, 0, 0, static_cast<std::uint8_t>(down ? 1 : 0)};
}

class HeldInputTracker {
public:
    void OnSent(const net::InputEventMsg& e) {
        if (e.kind == net::kInputKeyVk || e.kind == net::kInputKeyScan) {
            const Key k{e.kind, e.code};
            if (e.pressed) keys_.insert(k);
            else keys_.erase(k);
        } else if (e.kind == net::kInputMouseButton) {
            if (e.pressed) buttons_.insert(e.code);
            else buttons_.erase(e.code);
        }
    }
    [[nodiscard]] std::vector<net::InputEventMsg> ReleaseAll() {
        std::vector<net::InputEventMsg> out;
        for (const auto& k : keys_) out.push_back({k.kind, k.code, 0, 0, 0});
        for (const auto b : buttons_) out.push_back({net::kInputMouseButton, b, 0, 0, 0});
        keys_.clear();
        buttons_.clear();
        return out;
    }
    [[nodiscard]] std::size_t Count() const noexcept { return keys_.size() + buttons_.size(); }

private:
    struct Key {
        std::uint8_t kind;
        std::uint32_t code;
        auto operator<=>(const Key&) const = default;
    };
    std::set<Key> keys_;
    std::set<std::uint32_t> buttons_;
};

}  // namespace orbit::input
