#pragma once

#include <bit>
#include <cstdint>
#include <optional>

namespace orbit::diagnostics {

// Visual timestamp used to measure display-to-display latency on one machine.
// OrbitTestPattern draws it at the desktop origin; the client reads it back
// from decoded frames and compares it to its own clock (same QPC timebase).
//
// Layout (desktop pixels, starting at x=0,y=0): kBlocks squares of kBlockPx:
//   [white][black] start marker, then 40 data bits (LSB first, white = 1),
//   then one even-parity block.
struct LatencyBarcode {
    static constexpr int kBlockPx = 24;
    static constexpr int kDataBits = 40;
    static constexpr int kBlocks = 2 + kDataBits + 1;
    static constexpr std::uint64_t kMask = (1ull << kDataBits) - 1;

    // Bit value (true = white) of block `index` for timestamp `us`.
    [[nodiscard]] static constexpr bool BlockIsWhite(std::uint64_t us, int index) noexcept {
        if (index == 0) return true;
        if (index == 1) return false;
        const std::uint64_t v = us & kMask;
        if (index < 2 + kDataBits) return ((v >> (index - 2)) & 1) != 0;
        return (std::popcount(v) & 1) != 0;  // parity block
    }

    // Decodes block colours (true = white). Returns the 40-bit value or nullopt
    // when the marker or parity does not match (e.g. pattern not visible).
    [[nodiscard]] static constexpr std::optional<std::uint64_t> Decode(const bool (&blocks)[kBlocks]) noexcept {
        if (!blocks[0] || blocks[1]) return std::nullopt;
        std::uint64_t v = 0;
        for (int i = 0; i < kDataBits; ++i) {
            if (blocks[2 + i]) v |= 1ull << i;
        }
        if (blocks[2 + kDataBits] != ((std::popcount(v) & 1) != 0)) return std::nullopt;
        return v;
    }

    // Rebuilds a full timestamp from its low 40 bits, given a reference time
    // that is later than (and within ~12 days of) the encoded one.
    [[nodiscard]] static constexpr std::int64_t Expand(std::uint64_t low, std::int64_t referenceUs) noexcept {
        const auto ref = static_cast<std::uint64_t>(referenceUs);
        std::uint64_t candidate = (ref & ~kMask) | low;
        if (candidate > ref) candidate -= (1ull << kDataBits);
        return static_cast<std::int64_t>(candidate);
    }
};

}  // namespace orbit::diagnostics
