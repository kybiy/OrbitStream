#pragma once

// Immediate-mode widget layer used by the OrbitStream Host and Client (R4).
//
// Each frame the application calls widgets (Button, TextField, ...) with explicit
// rectangles. The layer:
//   * resolves hover/press against the PREVIOUS frame's element list (topmost wins, so
//     popups and modals drawn later correctly cover what is underneath);
//   * owns keyboard focus: Tab / Shift+Tab, spatial arrow navigation, Enter/Space
//     activation, Escape; a focus ring is shown only after keyboard use;
//   * records every interactive element with a role and accessible name (used for the
//     MSAA accessibility tree and for headless layout tests);
//   * schedules redraws only while something animates (no continuous rendering).

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ui/Canvas.h"
#include "ui/Theme.h"
#include "ui/Tooltip.h"

namespace orbit::ui {

enum class Role : std::uint8_t { Button, Link, TextField, CheckBox, ListItem, Tab, Slider, ComboBox, MenuItem, Group, Heading };

struct Element {
    std::uint64_t id = 0;
    Rect rect;     // full rectangle (may extend outside a scroll viewport)
    Rect visible;  // part actually on screen (empty when scrolled out)
    Role role = Role::Button;
    std::wstring name;
    std::wstring value;
    bool focusable = true;
    bool checked = false;
    bool disabled = false;
    bool selected = false;
    bool blocker = false;     // modal backdrop: covers everything below, not focusable
    bool scrollArea = false;  // receives mouse-wheel scrolling
    bool popupItem = false;   // belongs to the open dropdown
};

struct InputEvent {
    enum class Type : std::uint8_t { MouseMove, MouseDown, MouseUp, Wheel, KeyDown, Char, MouseLeave, Activate, Focus };
    Type type = Type::MouseMove;
    float x = 0, y = 0;  // DIPs
    int button = 0;      // 0 left, 1 right, 2 middle
    float wheel = 0;     // + = scroll up (notches)
    std::uint32_t vk = 0;
    wchar_t ch = 0;
    bool ctrl = false, shift = false, alt = false;
    std::uint64_t target = 0;  // Activate/Focus (accessibility)
};

enum class ButtonKind : std::uint8_t { Primary, Secondary, Ghost, Danger, Subtle };

struct FieldOptions {
    bool mono = false;
    bool readOnly = false;
    bool masked = false;
    std::size_t maxLength = 512;
    Icon leadingIcon = Icon::None;
};

struct FrameParams {
    Size viewport;
    Palette palette;
    std::int64_t nowUs = 0;
    bool reducedMotion = false;
};

class Ui {
public:
    explicit Ui(Canvas& canvas) : c_(canvas) {}

    void BeginFrame(const FrameParams& params, std::span<const InputEvent> events);
    void EndFrame();

    [[nodiscard]] Canvas& Draw() noexcept { return c_; }
    [[nodiscard]] const Palette& P() const noexcept { return params_.palette; }
    [[nodiscard]] Size Viewport() const noexcept { return params_.viewport; }
    [[nodiscard]] std::int64_t NowUs() const noexcept { return params_.nowUs; }
    [[nodiscard]] bool ReducedMotion() const noexcept { return params_.reducedMotion; }

    // ---- ids ---------------------------------------------------------------------
    [[nodiscard]] std::uint64_t Id(std::string_view s) const noexcept;
    void PushId(std::string_view s);
    void PushId(std::uint64_t v);
    void PopId();

    // ---- widgets (return true when activated by click, Enter/Space or accessibility) ----
    bool Button(std::string_view id, const Rect& r, std::wstring_view label, ButtonKind kind = ButtonKind::Secondary,
                Icon icon = Icon::None, bool enabled = true);
    bool IconButton(std::string_view id, const Rect& r, Icon icon, std::wstring_view accessibleName,
                    ButtonKind kind = ButtonKind::Ghost, bool enabled = true);
    bool NavItem(std::string_view id, const Rect& r, Icon icon, std::wstring_view label, bool selected, bool collapsed);
    bool Toggle(std::string_view id, const Rect& r, std::wstring_view label, bool& value, bool enabled = true);
    bool Checkbox(std::string_view id, const Rect& r, std::wstring_view label, bool& value, bool enabled = true);
    // Returns true when the text changed. Enter is reported through Submitted(id).
    bool TextField(std::string_view id, const Rect& r, std::wstring& text, std::wstring_view placeholder,
                   std::wstring_view accessibleName, const FieldOptions& opt = {});
    // R4.2: read-only text the user can select with the mouse and copy (Ctrl+C or right-click menu).
    // Single line; long text scrolls horizontally while selecting instead of being cut with "…".
    void SelectableText(std::string_view id, const Rect& r, std::wstring_view text, const TextStyle& style, Color color);
    bool Slider(std::string_view id, const Rect& r, float& value, float lo, float hi, std::wstring_view accessibleName);
    bool Segmented(std::string_view id, const Rect& r, std::span<const std::wstring> options, int& selected,
                   std::wstring_view accessibleName);
    bool Select(std::string_view id, const Rect& r, std::span<const std::wstring> options, int& selected,
                std::wstring_view accessibleName);
    // Clickable surface (cards, list rows). Draws only the hover/focus/selection state;
    // the caller draws the content on top.
    bool Card(std::string_view id, const Rect& r, std::wstring_view accessibleName, bool selected = false,
              Role role = Role::ListItem, float radius = tokens::kRadiusLg);
    bool Link(std::string_view id, const Rect& r, std::wstring_view label, const TextStyle& style);

    // ---- static drawing helpers -------------------------------------------------------
    void Panel(const Rect& r, float radius = tokens::kRadiusLg, bool raised = false);
    void Heading(const Rect& r, std::wstring_view text, float size = tokens::kTextHeadline);
    void Label(const Rect& r, std::wstring_view text, const TextStyle& style, Color color, const TextOptions& opt = {});
    // Pill badge anchored at (x, y) top-left; returns its width.
    float Badge(float x, float y, std::wstring_view text, Color fg, Color bg, Icon icon = Icon::None, float height = 24);
    [[nodiscard]] float BadgeWidth(std::wstring_view text, Icon icon = Icon::None, float height = 24);
    void StatusDot(Point c, Color color, float radius = 4.0f);
    void Spinner(Point c, float radius, Color color);
    void ProgressBar(const Rect& r, float t, Color color);
    void Divider(float x0, float x1, float y);
    void Placeholder(const Rect& r, std::wstring_view title, float radius);  // artwork placeholder

    // ---- layout containers ---------------------------------------------------------------
    // Returns the scroll offset; lay content out at y - offset. EndScroll receives the
    // total content height (used for clamping and the scrollbar).
    float BeginScroll(std::string_view id, const Rect& viewport);
    void EndScroll(float contentHeight);
    void ScrollTo(std::string_view id, float offset);
    // Modal region: Tab stays inside, a full-screen blocker swallows clicks underneath.
    void BeginModal(std::string_view id);
    void EndModal();
    // Draws after all regular content (popups). Captured lambdas must own their data.
    void Deferred(std::function<void()> fn) { deferred_.push_back(std::move(fn)); }

    // ---- state queries --------------------------------------------------------------------
    [[nodiscard]] bool Hovered(std::uint64_t id) const noexcept { return hot_ == id; }
    [[nodiscard]] bool Focused(std::uint64_t id) const noexcept { return focus_ == id; }
    [[nodiscard]] bool Submitted(std::string_view id) const noexcept { return submitted_ == Id(id); }
    [[nodiscard]] bool TextFocused() const noexcept { return textFocus_; }
    [[nodiscard]] bool FocusVisible() const noexcept { return focusVisible_; }
    void SetFocus(std::string_view id);
    void ClearFocus() noexcept { focus_ = 0; }
    [[nodiscard]] bool EscapePressed() const noexcept { return escape_; }
    void ConsumeEscape() noexcept { escape_ = false; }
    [[nodiscard]] Point Mouse() const noexcept { return mouse_; }
    [[nodiscard]] bool PopupOpen() const noexcept { return openPopup_ != 0; }
    // Keys not consumed by widgets (application shortcuts).
    [[nodiscard]] std::span<const InputEvent> UnhandledKeys() const noexcept { return unhandledKeys_; }

    // Smoothly moves a per-id value toward target (ease-out). Requests redraws while moving.
    float Animate(std::uint64_t id, float target, float durationMs = tokens::kMotionFast);
    void RequestRedrawIn(int ms);
    // -1 = nothing scheduled (static screen); otherwise milliseconds until the next frame.
    [[nodiscard]] int NextRedrawDelayMs() const noexcept;

    [[nodiscard]] const std::vector<Element>& Elements() const noexcept { return prev_; }
    [[nodiscard]] const std::vector<Element>& CurrentElements() const noexcept { return cur_; }
    [[nodiscard]] std::uint64_t FocusedId() const noexcept { return focus_; }
    // Diagnostics and tests: the element a click in this frame resolved to, and the topmost element at a point.
    [[nodiscard]] std::uint64_t ClickedId() const noexcept { return clicked_; }
    [[nodiscard]] std::uint64_t TopmostAt(Point p) const { return HitTest(p); }
    // R5.4.1: full text of the hover tooltip drawn this frame (empty when none); tooltip bubble rectangle.
    [[nodiscard]] const std::wstring& ActiveTooltip() const noexcept { return tooltipText_; }
    [[nodiscard]] Rect ActiveTooltipRect() const noexcept { return tooltipRect_; }

    // Clipboard hooks (set by the application; tests may stub them).
    std::function<std::wstring()> getClipboard;
    std::function<void(std::wstring_view)> setClipboard;

private:
    struct FieldState {
        std::size_t caret = 0, anchor = 0;
        float scrollX = 0;
    };
    struct AnimState {
        float value = 0, from = 0, target = 0;
        std::int64_t startUs = 0;
        float durationMs = 0;
        bool init = false;
    };
    struct ScrollState {
        float offset = 0, content = 0, viewportH = 0;
        float target = 0;
    };
    struct ScrollFrame {
        std::uint64_t id;
        Rect viewport;
    };

    bool Interact(std::uint64_t id, const Rect& r, Role role, std::wstring_view name, bool enabled, bool* pressed = nullptr);
    Element& Register(std::uint64_t id, const Rect& r, Role role, std::wstring_view name, bool focusable = true);
    void DrawFocusRing(std::uint64_t id, const Rect& r, float radius);
    [[nodiscard]] std::uint64_t HitTest(Point p, bool scrollOnly = false) const;
    void MoveFocus(int direction);
    void MoveFocusSpatial(int dx, int dy);
    [[nodiscard]] Rect CurrentClip() const;
    void HandleTextInput(std::uint64_t id, std::wstring& text, FieldState& st, const FieldOptions& opt, bool& changed);
    // R4.2: mouse selection (click, drag, Shift+click, double-click word, triple-click all), keyboard editing and
    // the Cut/Copy/Paste/Select all context menu, shared by TextField and SelectableText.
    void EditCore(std::uint64_t id, const Rect& elementRect, const Rect& inner, std::wstring& text, std::wstring_view shown,
                  FieldState& st, const FieldOptions& opt, const TextStyle& ts, bool& changed);
    [[nodiscard]] static std::uint64_t ContextMenuId(std::uint64_t target) noexcept { return (target * 0x9E3779B97F4A7C15ull) ^ 0xC0FFEE15C0FFEE15ull; }
    [[nodiscard]] static std::uint64_t ContextItemId(std::uint64_t menu, int i) noexcept { return (menu ^ (0x3C6EF372FE94F82Bull * static_cast<std::uint64_t>(i + 1))) | 1; }

    Canvas& c_;
    FrameParams params_;
    std::vector<std::uint64_t> idStack_;
    std::vector<Element> cur_, prev_;
    std::vector<ScrollFrame> scrollStack_;
    std::unordered_map<std::uint64_t, ScrollState> scrolls_;
    std::unordered_map<std::uint64_t, FieldState> fields_;
    std::unordered_map<std::uint64_t, AnimState> anims_;
    std::vector<std::function<void()>> deferred_;
    std::vector<InputEvent> textEvents_, unhandledKeys_;

    Point mouse_{-1, -1};
    bool mouseInside_ = false;
    bool mouseDown_ = false;
    std::uint64_t hot_ = 0, active_ = 0, clicked_ = 0, activated_ = 0, focus_ = 0, submitted_ = 0;
    std::uint64_t openPopup_ = 0, popupOpenedThisFrame_ = 0;
    std::uint64_t pendingFocus_ = 0;
    bool focusByKeyboard_ = false, focusVisible_ = false, textFocus_ = false, escape_ = false;
    std::vector<std::pair<std::uint64_t, float>> wheelEvents_;  // (scroll id, notches)
    std::size_t modalStart_ = SIZE_MAX, prevModalStart_ = SIZE_MAX;
    std::int64_t nextRedrawUs_ = 0;  // 0 = none
    std::int64_t caretEpochUs_ = 0;
    std::uint64_t pressedThisFrame_ = 0;
    int popupIndex_ = -1;
    // R4.2 text interaction.
    int clickCount_ = 0;             // 1 single, 2 double, 3 triple click (current press)
    bool shiftClick_ = false;        // the press had Shift held: extend the selection
    std::int64_t lastDownUs_ = 0;
    Point lastDownPos_{-100, -100};
    std::uint64_t lastDownId_ = 0;
    std::int64_t doubleClickUs_ = 500'000;
    std::uint64_t ctxTarget_ = 0;    // text element whose context menu is open (openPopup_ == ContextMenuId(target))
    Point ctxPos_{};
    // R5.4.1: hover tooltips for ellipsized text.
    TooltipTracker tooltip_;
    bool tooltipDismiss_ = false;
    std::wstring tooltipText_;
    Rect tooltipRect_{};
    void DrawTooltip(const TruncatedText& tip);
};

}  // namespace orbit::ui
