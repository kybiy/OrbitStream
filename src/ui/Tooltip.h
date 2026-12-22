#pragma once
// R5.4.1: hover tooltips for text the canvas had to cut with an ellipsis ("Solicitar adaptação de resolução do H...").
//
// Canvas::Text records every ellipsized text (full string, rectangle on screen, visible part and draw order).
// TooltipTracker decides, from those records and the mouse, whether a tooltip is due: after a short hover delay
// over the same truncated text, hidden at once on mouse leave, click, wheel, key press or when the text is no
// longer drawn (view switch, scrolled out). PlaceTooltip clamps the bubble inside the window. All pure logic:
// unit-testable without Direct2D.

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "ui/Canvas.h"

namespace orbit::ui {

// The topmost truncated text under the mouse (last drawn wins), or nullptr. `coveredFrom` = smallest element
// index of a modal backdrop / open popup item under the mouse: texts drawn before it are hidden behind it.
[[nodiscard]] inline const TruncatedText* TruncatedTextAt(const std::vector<TruncatedText>& texts, Point mouse,
                                                         std::size_t coveredFrom = SIZE_MAX) noexcept {
    for (auto it = texts.rbegin(); it != texts.rend(); ++it) {
        if (it->visible.w <= 0 || it->visible.h <= 0 || !it->visible.Contains(mouse)) continue;
        if (coveredFrom != SIZE_MAX && it->order <= coveredFrom) return nullptr;
        return &*it;
    }
    return nullptr;
}

// Bubble rectangle for a tooltip of `content` size (text + padding) anchored to `anchor` (the truncated text) at
// the mouse: below the anchor when it fits, otherwise above, horizontally starting at the mouse; always kept at
// least `margin` inside the viewport. Callers wrap the text to the returned width.
[[nodiscard]] inline Rect PlaceTooltip(Size content, const Rect& anchor, Point mouse, Size viewport, float margin = 8.0f,
                                       float gap = 6.0f) noexcept {
    const float maxW = std::max(1.0f, viewport.w - 2.0f * margin);
    const float maxH = std::max(1.0f, viewport.h - 2.0f * margin);
    const float w = std::min(content.w, maxW);
    const float h = std::min(content.h, maxH);
    float x = std::clamp(mouse.x - 12.0f, margin, std::max(margin, viewport.w - margin - w));
    float y = anchor.y + anchor.h + gap;
    if (y + h > viewport.h - margin) {
        const float above = anchor.y - gap - h;
        y = above >= margin ? above : std::max(margin, viewport.h - margin - h);
    }
    return {x, y, w, h};
}

class TooltipTracker {
public:
    static constexpr std::int64_t kDelayUs = 300'000;

    // Call once per frame (after everything was drawn). `dismiss` = a click, wheel or key happened this frame.
    // Returns the text to show now; `redrawInMs` > 0 asks for a redraw when the delay will have elapsed.
    std::optional<TruncatedText> Update(const std::vector<TruncatedText>& texts, Point mouse, bool mouseInside, bool dismiss,
                                        std::int64_t nowUs, std::size_t coveredFrom, int& redrawInMs) {
        redrawInMs = 0;
        const TruncatedText* hit = mouseInside ? TruncatedTextAt(texts, mouse, coveredFrom) : nullptr;
        if (!hit) {
            Clear();
            return std::nullopt;
        }
        const bool same = hovering_ && key_.full == hit->full && key_.rect == hit->rect;
        if (dismiss) {
            // Hidden immediately; it comes back only after the mouse moves to another truncated text.
            key_ = *hit;
            hovering_ = true;
            suppressed_ = true;
            return std::nullopt;
        }
        if (!same) {
            key_ = *hit;
            hovering_ = true;
            suppressed_ = false;
            sinceUs_ = nowUs;
        }
        if (suppressed_) return std::nullopt;
        const std::int64_t left = sinceUs_ + kDelayUs - nowUs;
        if (left > 0) {
            redrawInMs = static_cast<int>((left + 999) / 1000);
            return std::nullopt;
        }
        return key_;
    }

    void Clear() noexcept {
        hovering_ = false;
        suppressed_ = false;
        key_ = {};
    }

private:
    TruncatedText key_;
    bool hovering_ = false;
    bool suppressed_ = false;
    std::int64_t sinceUs_ = 0;
};

}  // namespace orbit::ui
