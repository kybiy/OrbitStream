#pragma once

// Direct2D/DirectWrite drawing layer shared by the Host and Client interfaces.
//
// * One solid-colour brush is reused for every fill/stroke (SetColor per call).
// * Text formats, text layouts (LRU), gradient brushes and icon geometries are cached,
//   so a redraw of an unchanged screen allocates nothing.
// * Begin(nullptr) gives a measure-only canvas (no GPU needed) used by layout tests.
// All coordinates are DIPs; the caller sets the device context DPI.

#include <d2d1_1.h>
#include <dwrite.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/Theme.h"

namespace orbit::ui {

using Microsoft::WRL::ComPtr;

struct Point {
    float x = 0, y = 0;
};
struct Size {
    float w = 0, h = 0;
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    [[nodiscard]] constexpr float Right() const noexcept { return x + w; }
    [[nodiscard]] constexpr float Bottom() const noexcept { return y + h; }
    [[nodiscard]] constexpr Point Center() const noexcept { return {x + w * 0.5f, y + h * 0.5f}; }
    [[nodiscard]] constexpr bool Contains(Point p) const noexcept { return p.x >= x && p.x < x + w && p.y >= y && p.y < y + h; }
    [[nodiscard]] constexpr Rect Inset(float d) const noexcept { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    [[nodiscard]] constexpr Rect Inset(float dx, float dy) const noexcept { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
    [[nodiscard]] constexpr Rect Offset(float dx, float dy) const noexcept { return {x + dx, y + dy, w, h}; }
    [[nodiscard]] constexpr bool Intersects(const Rect& o) const noexcept {
        return x < o.x + o.w && o.x < x + w && y < o.y + o.h && o.y < y + h;
    }
    [[nodiscard]] Rect Intersect(const Rect& o) const noexcept;
    // Slices (do not modify *this).
    [[nodiscard]] constexpr Rect Left(float lw) const noexcept { return {x, y, lw, h}; }
    [[nodiscard]] constexpr Rect RightPart(float rw) const noexcept { return {x + w - rw, y, rw, h}; }
    [[nodiscard]] constexpr Rect Top(float th) const noexcept { return {x, y, w, th}; }
    [[nodiscard]] constexpr Rect BottomPart(float bh) const noexcept { return {x, y + h - bh, w, bh}; }
    [[nodiscard]] constexpr bool operator==(const Rect&) const noexcept = default;
};

enum class Weight : std::uint16_t { Regular = 400, Medium = 500, Semibold = 600, Bold = 700 };
enum class Font : std::uint8_t { Text, Display, Mono };

struct TextStyle {
    float size = tokens::kTextBody;
    Weight weight = Weight::Regular;
    Font font = Font::Text;
};
enum class HAlign : std::uint8_t { Left, Center, Right };
enum class VAlign : std::uint8_t { Top, Center, Bottom };
struct TextOptions {
    HAlign h = HAlign::Left;
    VAlign v = VAlign::Center;
    bool wrap = false;
    bool ellipsis = true;
};

// R5.4.1: a text drawn cut with an ellipsis (see ui/Tooltip.h).
struct TruncatedText {
    Rect rect;              // where the text was laid out
    Rect visible;           // rect intersected with the active clip (scroll viewports)
    std::wstring full;      // the complete, untruncated text
    std::size_t order = 0;  // UI element count when it was drawn (draw order vs. modals / popups)
};
// True when the natural (unwrapped) width does not fit, or the wrapped height does not fit. Half a DIP of slack.
[[nodiscard]] inline bool IsTextTruncated(float naturalWidth, float naturalHeight, float boxWidth, float boxHeight, bool wrap) noexcept {
    return wrap ? naturalHeight > boxHeight + 0.5f : naturalWidth > boxWidth + 0.5f;
}

enum class Icon : std::uint8_t {
    None, Home, Library, Monitor, Settings, Activity, Play, Plus, Link, Trash, Search, ChevronLeft, ChevronRight,
    ChevronDown, Close, Fullscreen, ExitFullscreen, Volume, VolumeMute, MicOff, Mouse, Keyboard, Shield, Wifi, WifiOff,
    Refresh, Disconnect, Check, Alert, Info, Gamepad, Cpu, Copy, Edit, Stop, Users, Key, Folder, Menu, Sort, Download,
    Clock, Power, Eye, Lock, Globe, Sun, Moon, Pause, Count
};

class Canvas {
public:
    Canvas();
    ~Canvas();
    Canvas(const Canvas&) = delete;
    Canvas& operator=(const Canvas&) = delete;

    [[nodiscard]] bool Ok() const noexcept { return dwrite_ != nullptr; }
    // dc == nullptr: measure-only frame (draw calls are no-ops).
    void Begin(ID2D1DeviceContext* dc);
    void End();
    [[nodiscard]] bool Drawing() const noexcept { return dc_ != nullptr; }
    [[nodiscard]] ID2D1DeviceContext* Context() const noexcept { return dc_; }
    [[nodiscard]] IDWriteFactory* DWrite() const noexcept { return dwrite_.Get(); }

    void Clear(Color c);
    void FillRect(const Rect& r, Color c);
    void FillRound(const Rect& r, float radius, Color c);
    void StrokeRound(const Rect& r, float radius, Color c, float width = 1.0f);
    void FillRoundVertical(const Rect& r, float radius, Color top, Color bottom);
    void FillRectHorizontal(const Rect& r, Color left, Color right);
    void FillCircle(Point c, float radius, Color col);
    void StrokeCircle(Point c, float radius, Color col, float width);
    void Line(Point a, Point b, Color c, float width = 1.0f);
    void Arc(Point c, float radius, float startDeg, float sweepDeg, Color col, float width);

    void Text(std::wstring_view text, const Rect& r, const TextStyle& style, Color c, const TextOptions& opt = {});
    [[nodiscard]] Size Measure(std::wstring_view text, const TextStyle& style, float maxWidth = 100000.0f, bool wrap = false);
    // Index of the caret position nearest to x (for text fields), and x of a caret index.
    [[nodiscard]] std::size_t HitTestText(std::wstring_view text, const TextStyle& style, float x);
    [[nodiscard]] float CaretX(std::wstring_view text, const TextStyle& style, std::size_t index);

    void DrawIcon(Icon icon, const Rect& r, Color c, float stroke = tokens::kStroke);
    void DrawLogo(const Rect& r, Color accent, Color planet);
    // cover = fill and crop; otherwise fit inside. radius > 0 clips to a rounded rectangle.
    void Image(ID2D1Bitmap* bmp, const Rect& dst, float radius, float opacity = 1.0f, bool cover = true);

    void PushClip(const Rect& r);
    void PopClip();

    // R5.4.1: ellipsized texts drawn since Begin() (for hover tooltips) and the draw-order tag stamped on them.
    [[nodiscard]] const std::vector<TruncatedText>& Truncated() const noexcept { return truncated_; }
    void SetOrderTag(std::size_t tag) noexcept { orderTag_ = tag; }

    // Drops cached text layouts (call after a language/font change or periodically).
    void TrimCaches();
    [[nodiscard]] std::size_t CachedLayouts() const noexcept { return layoutLru_.size(); }

private:
    IDWriteTextFormat* Format(const TextStyle& style, const TextOptions& opt);
    IDWriteTextLayout* Layout(std::wstring_view text, const TextStyle& style, const TextOptions& opt, float w, float h);
    ID2D1SolidColorBrush* Brush(Color c);
    ID2D1Geometry* IconGeometry(Icon icon);

    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<IDWriteInlineObject> ellipsis_;
    std::vector<TruncatedText> truncated_;
    std::vector<Rect> clipStack_;
    std::size_t orderTag_ = 0;
    std::wstring textFamily_, displayFamily_, monoFamily_;
    std::unordered_map<std::uint64_t, ComPtr<IDWriteTextFormat>> formats_;

    struct LayoutEntry {
        ComPtr<IDWriteTextLayout> layout;
        std::list<std::wstring>::iterator lru;
    };
    std::unordered_map<std::wstring, LayoutEntry> layouts_;
    std::list<std::wstring> layoutLru_;

    ID2D1DeviceContext* dc_ = nullptr;
    ComPtr<ID2D1Factory> factory_;  // factory of the current device context (icons must match it)
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1DeviceContext> brushOwner_;
    std::unordered_map<std::uint64_t, ComPtr<ID2D1GradientStopCollection>> gradients_;
    std::unordered_map<int, ComPtr<ID2D1PathGeometry>> icons_;
    ComPtr<ID2D1StrokeStyle> roundStroke_;
    int clipDepth_ = 0;
};

}  // namespace orbit::ui
