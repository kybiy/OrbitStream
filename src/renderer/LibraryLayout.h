#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace orbit::renderer {

struct LibraryCardRect {
    float x = 0, y = 0, w = 0, h = 0;
    float coverX = 0, coverY = 0, coverW = 0, coverH = 0;
    float titleX = 0, titleY = 0, titleW = 0, titleH = 0;
    float playX = 0, playY = 0, playW = 0, playH = 0;
};

struct LibraryGridLayout {
    float topY = 0;
    float cardW = 0;
    float cardH = 0;
    int columns = 1;
    std::vector<LibraryCardRect> cards;
};

struct LibraryHit {
    int cardIndex = -1;
    bool onPlayButton = false;
};

[[nodiscard]] inline LibraryGridLayout ComputeLibraryGrid(std::uint32_t viewW, std::uint32_t viewH,
                                                          std::size_t count, float topOffset = 104.0f) {
    LibraryGridLayout out;
    out.topY = topOffset;
    const float vw = static_cast<float>(std::max<std::uint32_t>(viewW, 320u));
    (void)viewH;
    const float marginX = 28.0f;
    const float gap = 18.0f;
    const float availW = std::max(200.0f, vw - 2.0f * marginX);

    constexpr float kIdealCardW = 216.0f;
    int cols = std::max(1, static_cast<int>((availW + gap) / (kIdealCardW + gap)));
    cols = std::min(cols, 5);
    const float cardW = std::clamp((availW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols), 170.0f, 250.0f);
    const float coverH = cardW * 0.72f;
    const float cardH = coverH + 92.0f;

    out.columns = cols;
    out.cardW = cardW;
    out.cardH = cardH;
    out.cards.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        const int col = static_cast<int>(i % static_cast<std::size_t>(cols));
        const int row = static_cast<int>(i / static_cast<std::size_t>(cols));
        const float x = marginX + static_cast<float>(col) * (cardW + gap);
        const float y = topOffset + static_cast<float>(row) * (cardH + gap);

        LibraryCardRect r{};
        r.x = x;
        r.y = y;
        r.w = cardW;
        r.h = cardH;

        const float pad = 10.0f;
        r.coverX = x + pad;
        r.coverY = y + pad;
        r.coverW = cardW - 2.0f * pad;
        r.coverH = coverH - 6.0f;

        r.titleX = x + pad;
        r.titleY = r.coverY + r.coverH + 8.0f;
        r.titleW = cardW - 2.0f * pad;
        r.titleH = 34.0f;

        r.playX = x + pad;
        r.playY = y + cardH - 38.0f;
        r.playW = cardW - 2.0f * pad;
        r.playH = 28.0f;
        out.cards.push_back(r);
    }
    return out;
}

[[nodiscard]] inline LibraryHit HitTestLibraryGrid(const LibraryGridLayout& layout, float px, float py) noexcept {
    LibraryHit hit;
    for (int i = 0; i < static_cast<int>(layout.cards.size()); ++i) {
        const auto& c = layout.cards[static_cast<std::size_t>(i)];
        if (px >= c.x && px <= c.x + c.w && py >= c.y && py <= c.y + c.h) {
            hit.cardIndex = i;
            hit.onPlayButton = (px >= c.playX && px <= c.playX + c.playW && py >= c.playY && py <= c.playY + c.playH);
            break;
        }
    }
    return hit;
}

}  // namespace orbit::renderer
