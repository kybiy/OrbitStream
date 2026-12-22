#pragma once

// MSAA accessibility for the custom-drawn interfaces: every element the immediate-mode
// layer registered (buttons, fields, cards, tabs, ...) is exposed as a child of the
// window's client object with role, name, value, state and on-screen location.
// Screen readers (Narrator, NVDA) can read and activate them; focus changes raise
// EVENT_OBJECT_FOCUS.

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "ui/Ui.h"

namespace orbit::ui {

class AccessibleTree {
public:
    explicit AccessibleTree(HWND hwnd) : hwnd_(hwnd) {}

    // Render thread: publish the latest frame's elements (DIPs) and the DIP->pixel scale.
    void Publish(const std::vector<Element>& elements, float scale, std::uint64_t focusedId);
    // UI thread: answer WM_GETOBJECT.
    LRESULT HandleGetObject(WPARAM wp, LPARAM lp);

    // Called (UI thread) when an assistive technology activates or focuses an element.
    std::function<void(std::uint64_t id)> onActivate;
    std::function<void(std::uint64_t id)> onFocus;

    struct Snapshot {
        std::vector<Element> elements;  // interactive / heading elements only
        float scale = 1.0f;
        std::uint64_t focused = 0;
    };
    [[nodiscard]] Snapshot Get() const;
    [[nodiscard]] HWND Hwnd() const noexcept { return hwnd_; }

private:
    HWND hwnd_;
    mutable std::mutex mutex_;
    Snapshot snap_;
};

}  // namespace orbit::ui
