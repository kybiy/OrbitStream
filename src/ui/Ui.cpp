#include "ui/Ui.h"

#include "core/Locale.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cwctype>

namespace orbit::ui {
namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ull, kFnvPrime = 1099511628211ull;

std::uint64_t Fnv(std::string_view s, std::uint64_t seed) noexcept {
    std::uint64_t h = seed;
    for (unsigned char ch : s) {
        h ^= ch;
        h *= kFnvPrime;
    }
    return h ? h : 1;
}

bool Activatable(Role r) noexcept {
    return r == Role::Button || r == Role::Link || r == Role::CheckBox || r == Role::ListItem || r == Role::Tab ||
           r == Role::ComboBox || r == Role::MenuItem;
}

std::wstring Bullets(std::size_t n) { return std::wstring(n, L'•'); }

}  // namespace

// ---------------------------------------------------------------------------- ids
std::uint64_t Ui::Id(std::string_view s) const noexcept {
    return Fnv(s, idStack_.empty() ? kFnvOffset : idStack_.back());
}
void Ui::PushId(std::string_view s) { idStack_.push_back(Id(s)); }
void Ui::PushId(std::uint64_t v) {
    // splitmix64 of (seed, v). R4 used `(seed ^ (v + k + ...)) | 1`, whose "| 1" made consecutive
    // values collide (0/1, 2/3, ...): two widgets then shared one id and a click fired both.
    const std::uint64_t seed = idStack_.empty() ? kFnvOffset : idStack_.back();
    std::uint64_t z = seed + 0x9E3779B97F4A7C15ull * (v + 1);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    idStack_.push_back(z ? z : 1);
}
void Ui::PopId() {
    if (!idStack_.empty()) idStack_.pop_back();
}

// ---------------------------------------------------------------------------- frame
std::uint64_t Ui::HitTest(Point p, bool scrollOnly) const {
    for (auto it = prev_.rbegin(); it != prev_.rend(); ++it) {
        if (it->visible.w <= 0 || it->visible.h <= 0 || !it->visible.Contains(p)) continue;
        if (it->blocker) return scrollOnly ? 0 : it->id;
        if (scrollOnly) {
            if (it->scrollArea) return it->id;
            continue;
        }
        if (it->scrollArea) continue;
        return it->id;
    }
    return 0;
}

void Ui::BeginFrame(const FrameParams& p, std::span<const InputEvent> events) {
    params_ = p;
    doubleClickUs_ = static_cast<std::int64_t>(::GetDoubleClickTime()) * 1000;
    prev_.swap(cur_);
    cur_.clear();
    prevModalStart_ = modalStart_;
    modalStart_ = SIZE_MAX;
    clicked_ = activated_ = submitted_ = pressedThisFrame_ = 0;
    escape_ = false;
    textEvents_.clear();
    unhandledKeys_.clear();
    wheelEvents_.clear();
    deferred_.clear();
    scrollStack_.clear();
    idStack_.clear();
    nextRedrawUs_ = 0;
    popupOpenedThisFrame_ = 0;
    if (pendingFocus_) {
        focus_ = pendingFocus_;
        pendingFocus_ = 0;
    }

    auto find = [this](std::uint64_t id) -> const Element* {
        if (!id) return nullptr;
        for (const auto& e : prev_) {
            if (e.id == id) return &e;
        }
        return nullptr;
    };
    tooltipDismiss_ = std::any_of(events.begin(), events.end(), [](const InputEvent& e) {
        return e.type == InputEvent::Type::MouseDown || e.type == InputEvent::Type::Wheel || e.type == InputEvent::Type::KeyDown ||
               e.type == InputEvent::Type::Char;
    });
    hot_ = mouseInside_ ? HitTest(mouse_) : 0;

    for (const auto& e : events) {
        switch (e.type) {
            case InputEvent::Type::MouseMove:
                mouse_ = {e.x, e.y};
                mouseInside_ = true;
                hot_ = HitTest(mouse_);
                break;
            case InputEvent::Type::MouseLeave:
                mouseInside_ = false;
                hot_ = 0;
                break;
            case InputEvent::Type::MouseDown: {
                mouse_ = {e.x, e.y};
                mouseInside_ = true;
                hot_ = HitTest(mouse_);
                if (e.button == 1) {
                    // Right-click on text opens Cut/Copy/Paste/Select all; anywhere else it closes popups.
                    const Element* rel = find(hot_);
                    if (rel && rel->role == Role::TextField && !rel->disabled) {
                        focus_ = hot_;
                        ctxTarget_ = hot_;
                        ctxPos_ = mouse_;
                        openPopup_ = ContextMenuId(hot_);
                        popupOpenedThisFrame_ = openPopup_;
                    } else if (openPopup_ && !(rel && rel->popupItem)) {
                        openPopup_ = 0;
                    }
                    break;
                }
                if (e.button != 0) break;
                {
                    const bool closeBy = std::abs(e.x - lastDownPos_.x) <= 4 && std::abs(e.y - lastDownPos_.y) <= 4;
                    clickCount_ = (hot_ && hot_ == lastDownId_ && closeBy && params_.nowUs - lastDownUs_ <= doubleClickUs_) ? std::min(clickCount_ + 1, 3) : 1;
                    lastDownUs_ = params_.nowUs;
                    lastDownPos_ = mouse_;
                    lastDownId_ = hot_;
                    shiftClick_ = e.shift;
                }
                mouseDown_ = true;
                active_ = hot_;
                pressedThisFrame_ = hot_;
                focusVisible_ = false;
                const Element* el = find(hot_);
                if (openPopup_ && hot_ != openPopup_ && !(el && el->popupItem)) openPopup_ = 0;
                if (el && el->focusable && !el->disabled) focus_ = hot_;
                else if (!el || !el->popupItem) focus_ = 0;
                caretEpochUs_ = params_.nowUs;
                break;
            }
            case InputEvent::Type::MouseUp:
                mouse_ = {e.x, e.y};
                hot_ = HitTest(mouse_);
                if (e.button != 0) break;
                mouseDown_ = false;
                if (active_ && active_ == hot_) clicked_ = active_;
                break;
            case InputEvent::Type::Wheel:
                mouse_ = {e.x, e.y};
                wheelEvents_.push_back({HitTest(mouse_, true), e.wheel});
                break;
            case InputEvent::Type::Activate:
                activated_ = e.target;
                break;
            case InputEvent::Type::Focus:
                focus_ = e.target;
                break;
            case InputEvent::Type::Char: {
                const Element* fe = find(focus_);
                if (fe && fe->role == Role::TextField) textEvents_.push_back(e);
                break;
            }
            case InputEvent::Type::KeyDown: {
                const Element* fe = find(focus_);
                const Role fr = fe ? fe->role : Role::Group;
                if (e.vk == VK_ESCAPE) {
                    if (openPopup_) openPopup_ = 0;
                    else escape_ = true;
                    break;
                }
                if (e.vk == VK_TAB && !e.ctrl && !e.alt) {
                    if (openPopup_) openPopup_ = 0;
                    MoveFocus(e.shift ? -1 : 1);
                    focusVisible_ = true;
                    break;
                }
                if (fr == Role::TextField) {
                    if (e.vk == VK_APPS || (e.vk == VK_F10 && e.shift)) {  // keyboard context menu
                        ctxTarget_ = focus_;
                        ctxPos_ = {fe->visible.x + 8, fe->visible.Bottom()};
                        openPopup_ = ContextMenuId(focus_);
                        popupOpenedThisFrame_ = openPopup_;
                        break;
                    }
                    textEvents_.push_back(e);
                    caretEpochUs_ = params_.nowUs;
                    break;
                }
                const bool arrows = e.vk == VK_LEFT || e.vk == VK_RIGHT || e.vk == VK_UP || e.vk == VK_DOWN;
                if (openPopup_ && (e.vk == VK_UP || e.vk == VK_DOWN || e.vk == VK_RETURN || e.vk == VK_SPACE)) {
                    textEvents_.push_back(e);
                    break;
                }
                if (arrows && (fr == Role::Slider || (fr == Role::Tab && (e.vk == VK_LEFT || e.vk == VK_RIGHT)))) {
                    textEvents_.push_back(e);
                    focusVisible_ = true;
                    break;
                }
                if (arrows && !e.ctrl && !e.alt) {
                    MoveFocusSpatial(e.vk == VK_LEFT ? -1 : e.vk == VK_RIGHT ? 1 : 0,
                                     e.vk == VK_UP ? -1 : e.vk == VK_DOWN ? 1 : 0);
                    focusVisible_ = true;
                    break;
                }
                if ((e.vk == VK_RETURN || e.vk == VK_SPACE) && fe && Activatable(fr) && !fe->disabled) {
                    activated_ = focus_;
                    focusVisible_ = true;
                    break;
                }
                unhandledKeys_.push_back(e);
                break;
            }
        }
    }
    const Element* fe = find(focus_);
    textFocus_ = fe && fe->role == Role::TextField;
}

void Ui::EndFrame() {
    auto deferred = std::move(deferred_);
    deferred_.clear();
    for (auto& fn : deferred) fn();
    while (!scrollStack_.empty()) EndScroll(0);
    // R5.4.1: tooltip with the full text of an ellipsized label under the mouse, drawn above everything.
    std::size_t coveredFrom = SIZE_MAX;
    for (std::size_t i = 0; i < cur_.size(); ++i) {
        const auto& e = cur_[i];
        if ((e.blocker || e.popupItem) && e.visible.Contains(mouse_)) {
            coveredFrom = i;
            break;
        }
    }
    int tooltipRedrawMs = 0;
    const auto tip = tooltip_.Update(c_.Truncated(), mouse_, mouseInside_, tooltipDismiss_, params_.nowUs, coveredFrom, tooltipRedrawMs);
    if (tooltipRedrawMs > 0) RequestRedrawIn(tooltipRedrawMs);
    tooltipText_.clear();
    tooltipRect_ = {};
    if (tip) DrawTooltip(*tip);
    if (!mouseDown_) active_ = 0;
    if (focus_) {
        const bool present = std::any_of(cur_.begin(), cur_.end(), [&](const Element& e) { return e.id == focus_; });
        if (!present) focus_ = 0;
    }
    if (openPopup_ && !std::any_of(cur_.begin(), cur_.end(), [&](const Element& e) { return e.id == openPopup_; })) {
        openPopup_ = 0;
    }
    focusByKeyboard_ = false;
}

void Ui::SetFocus(std::string_view id) { pendingFocus_ = Id(id); }

void Ui::RequestRedrawIn(int ms) {
    const std::int64_t at = params_.nowUs + static_cast<std::int64_t>(std::max(ms, 0)) * 1000;
    if (nextRedrawUs_ == 0 || at < nextRedrawUs_) nextRedrawUs_ = at;
}

int Ui::NextRedrawDelayMs() const noexcept {
    if (nextRedrawUs_ == 0) return -1;
    return static_cast<int>(std::max<std::int64_t>(0, (nextRedrawUs_ - params_.nowUs) / 1000));
}

float Ui::Animate(std::uint64_t id, float target, float durationMs) {
    auto& a = anims_[id ^ 0xA5A5A5A5A5A5A5A5ull];
    if (!a.init || params_.reducedMotion || durationMs <= 0) {
        a = {target, target, target, params_.nowUs, durationMs, true};
        return target;
    }
    if (a.target != target) {
        a.from = a.value;
        a.target = target;
        a.startUs = params_.nowUs;
        a.durationMs = durationMs;
    }
    const float t = std::clamp(static_cast<float>(params_.nowUs - a.startUs) / (a.durationMs * 1000.0f), 0.0f, 1.0f);
    const float eased = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
    a.value = a.from + (a.target - a.from) * eased;
    if (t < 1.0f) RequestRedrawIn(16);
    return a.value;
}

Rect Ui::CurrentClip() const {
    Rect clip{0, 0, params_.viewport.w, params_.viewport.h};
    for (const auto& s : scrollStack_) clip = clip.Intersect(s.viewport);
    return clip;
}

Element& Ui::Register(std::uint64_t id, const Rect& r, Role role, std::wstring_view name, bool focusable) {
    Element e;
    e.id = id;
    e.rect = r;
    e.visible = r.Intersect(CurrentClip());
    e.role = role;
    e.name.assign(name);
    e.focusable = focusable;
    cur_.push_back(std::move(e));
    c_.SetOrderTag(cur_.size());  // R5.4.1: texts drawn from here on are above this element
    // Keep the keyboard-focused element visible inside its scroll area.
    if (focusable && id == focus_ && focusByKeyboard_ && !scrollStack_.empty()) {
        const auto& sf = scrollStack_.back();
        auto& st = scrolls_[sf.id];
        float delta = 0;
        if (r.y < sf.viewport.y) delta = r.y - sf.viewport.y - tokens::kSpace4;
        else if (r.Bottom() > sf.viewport.Bottom()) delta = r.Bottom() - sf.viewport.Bottom() + tokens::kSpace4;
        if (delta != 0) {
            st.offset = std::max(0.0f, st.offset + delta);
            RequestRedrawIn(0);
        }
    }
    return cur_.back();
}

bool Ui::Interact(std::uint64_t id, const Rect& r, Role role, std::wstring_view name, bool enabled, bool* pressed) {
    Element& e = Register(id, r, role, name, true);
    e.disabled = !enabled;
    if (pressed) *pressed = enabled && active_ == id && hot_ == id && mouseDown_;
    return enabled && (clicked_ == id || activated_ == id);
}

void Ui::DrawFocusRing(std::uint64_t id, const Rect& r, float radius) {
    if (focusVisible_ && focus_ == id) c_.StrokeRound(r.Inset(-3), radius + 3, P().focusRing, 2.0f);
}

void Ui::MoveFocus(int direction) {
    std::vector<const Element*> list;
    const std::size_t start = prevModalStart_ != SIZE_MAX ? prevModalStart_ : 0;
    for (std::size_t i = start; i < prev_.size(); ++i) {
        const auto& e = prev_[i];
        if (e.focusable && !e.disabled && !e.blocker && !e.scrollArea && e.rect.w > 0) list.push_back(&e);
    }
    if (list.empty()) return;
    int idx = -1;
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        if (list[static_cast<std::size_t>(i)]->id == focus_) idx = i;
    }
    const int n = static_cast<int>(list.size());
    idx = idx < 0 ? (direction > 0 ? 0 : n - 1) : ((idx + direction) % n + n) % n;
    focus_ = list[static_cast<std::size_t>(idx)]->id;
    focusByKeyboard_ = true;
}

void Ui::MoveFocusSpatial(int dx, int dy) {
    const Element* cur = nullptr;
    for (const auto& e : prev_) {
        if (e.id == focus_) cur = &e;
    }
    if (!cur) {
        MoveFocus(1);
        return;
    }
    const Point c = cur->rect.Center();
    const std::size_t start = prevModalStart_ != SIZE_MAX ? prevModalStart_ : 0;
    const Element* best = nullptr;
    float bestScore = 1e30f;
    for (std::size_t i = start; i < prev_.size(); ++i) {
        const auto& e = prev_[i];
        if (&e == cur || !e.focusable || e.disabled || e.blocker || e.scrollArea) continue;
        const Point o = e.rect.Center();
        const float ddx = o.x - c.x, ddy = o.y - c.y;
        const float primary = dx != 0 ? ddx * static_cast<float>(dx) : ddy * static_cast<float>(dy);
        if (primary <= 1.0f) continue;
        const float secondary = dx != 0 ? std::fabs(ddy) : std::fabs(ddx);
        const float score = primary + secondary * 2.0f;
        if (score < bestScore) {
            bestScore = score;
            best = &e;
        }
    }
    if (best) {
        focus_ = best->id;
        focusByKeyboard_ = true;
    }
}

// ---------------------------------------------------------------------------- widgets
bool Ui::Button(std::string_view sid, const Rect& r, std::wstring_view label, ButtonKind kind, Icon icon, bool enabled) {
    const std::uint64_t id = Id(sid);
    bool pressed = false;
    const bool clicked = Interact(id, r, Role::Button, label, enabled, &pressed);
    const Palette& p = P();
    const float hover = Animate(id, enabled && Hovered(id) ? 1.0f : 0.0f);
    Color bg{}, fg{}, border{0, 0, 0, 0};
    switch (kind) {
        case ButtonKind::Primary:
            bg = pressed ? p.accentPressed : p.accent.Mix(p.accentHover, hover);
            fg = p.onAccent;
            break;
        case ButtonKind::Secondary:
            bg = pressed ? p.surfacePressed : p.surfaceRaised.Mix(p.surfaceHover, hover);
            fg = p.text;
            border = p.borderStrong;
            break;
        case ButtonKind::Ghost:
            bg = pressed ? p.surfacePressed : p.surfaceHover.WithAlpha(hover);
            fg = p.text;
            break;
        case ButtonKind::Danger:
            bg = p.danger.WithAlpha(pressed ? 0.30f : 0.14f + 0.08f * hover);
            fg = p.danger;
            break;
        case ButtonKind::Subtle:
            bg = pressed ? p.accentSoft.WithAlpha(p.accentSoft.a * 1.8f) : p.accentSoft.WithAlpha(p.accentSoft.a * (1.0f + 0.6f * hover));
            fg = p.accent;
            break;
    }
    if (!enabled) {
        bg = bg.WithAlpha(bg.a * 0.45f);
        fg = fg.WithAlpha(0.45f);
        border = border.WithAlpha(border.a * 0.5f);
    }
    c_.FillRound(r, tokens::kRadiusMd, bg);
    if (border.a > 0) c_.StrokeRound(r, tokens::kRadiusMd, border, 1.0f);
    const TextStyle ts{r.h >= tokens::kControlLargeH ? tokens::kTextSubtitle : tokens::kTextBody, Weight::Semibold};
    const float iconSz = icon != Icon::None ? tokens::kIconSize : 0.0f;
    const float gap = (icon != Icon::None && !label.empty()) ? tokens::kSpace2 : 0.0f;
    const float textW = label.empty() ? 0.0f : std::min(c_.Measure(label, ts).w, r.w - 2 * tokens::kSpace3 - iconSz - gap);
    const float total = iconSz + gap + textW;
    float x = r.x + (r.w - total) * 0.5f;
    if (icon != Icon::None) {
        c_.DrawIcon(icon, {x, r.y + (r.h - iconSz) * 0.5f, iconSz, iconSz}, fg);
        x += iconSz + gap;
    }
    if (!label.empty()) c_.Text(label, {x, r.y, textW + 1, r.h}, ts, fg, {HAlign::Left, VAlign::Center, false, true});
    DrawFocusRing(id, r, tokens::kRadiusMd);
    return clicked;
}

bool Ui::IconButton(std::string_view sid, const Rect& r, Icon icon, std::wstring_view name, ButtonKind kind, bool enabled) {
    const bool clicked = Button(sid, r, std::wstring_view{}, kind, icon, enabled);
    const std::uint64_t id = Id(sid);
    for (auto it = cur_.rbegin(); it != cur_.rend(); ++it) {
        if (it->id == id) {
            it->name.assign(name);  // icon-only buttons still have an accessible name
            break;
        }
    }
    return clicked;
}

bool Ui::NavItem(std::string_view sid, const Rect& r, Icon icon, std::wstring_view label, bool selected, bool collapsed) {
    const std::uint64_t id = Id(sid);
    const bool clicked = Interact(id, r, Role::Tab, label, true);
    cur_.back().selected = selected;
    const Palette& p = P();
    const float hover = Animate(id, Hovered(id) ? 1.0f : 0.0f);
    if (selected) {
        c_.FillRound(r, tokens::kRadiusMd, p.accentSoft);
        c_.FillRound({r.x + 2, r.y + r.h * 0.25f, 3, r.h * 0.5f}, 1.5f, p.accent);
    } else if (hover > 0.01f) {
        c_.FillRound(r, tokens::kRadiusMd, p.surfaceHover.WithAlpha(hover));
    }
    const Color fg = selected ? p.text : p.textMuted.Mix(p.text, hover);
    const float iconSz = 20;
    if (collapsed) {
        c_.DrawIcon(icon, {r.x + (r.w - iconSz) * 0.5f, r.y + (r.h - iconSz) * 0.5f, iconSz, iconSz}, selected ? p.accent : fg);
    } else {
        c_.DrawIcon(icon, {r.x + tokens::kSpace4, r.y + (r.h - iconSz) * 0.5f, iconSz, iconSz}, selected ? p.accent : fg);
        const float tx = r.x + tokens::kSpace4 + iconSz + tokens::kSpace3;
        c_.Text(label, {tx, r.y, r.Right() - tx - tokens::kSpace2, r.h}, {tokens::kTextBody, selected ? Weight::Semibold : Weight::Medium}, fg);
    }
    DrawFocusRing(id, r, tokens::kRadiusMd);
    return clicked;
}

bool Ui::Toggle(std::string_view sid, const Rect& r, std::wstring_view label, bool& value, bool enabled) {
    const std::uint64_t id = Id(sid);
    const bool clicked = Interact(id, r, Role::CheckBox, label, enabled);
    if (clicked) value = !value;
    cur_.back().checked = value;
    const Palette& p = P();
    const float on = Animate(id, value ? 1.0f : 0.0f, tokens::kMotionNormal);
    const float sw = 40, sh = 22;
    const Rect track{r.Right() - sw, r.y + (r.h - sh) * 0.5f, sw, sh};
    const float a = enabled ? 1.0f : 0.45f;
    c_.FillRound(track, sh * 0.5f, p.field.Mix(p.accent, on).WithAlpha(a));
    if (on < 0.99f) c_.StrokeRound(track, sh * 0.5f, p.borderStrong.WithAlpha(a * (1.0f - on)), 1.2f);
    const float knob = sh - 8;
    const float kx = track.x + 4 + (track.w - knob - 8) * on;
    c_.FillCircle({kx + knob * 0.5f, track.y + sh * 0.5f}, knob * 0.5f, p.textMuted.Mix(p.onAccent, on).WithAlpha(a));
    if (!label.empty() && r.w > sw + 24) {
        c_.Text(label, {r.x, r.y, r.w - sw - tokens::kSpace3, r.h}, {tokens::kTextBody}, enabled ? p.text : p.textFaint);
    }
    DrawFocusRing(id, track, sh * 0.5f);
    return clicked;
}

bool Ui::Checkbox(std::string_view sid, const Rect& r, std::wstring_view label, bool& value, bool enabled) {
    const std::uint64_t id = Id(sid);
    const bool clicked = Interact(id, r, Role::CheckBox, label, enabled);
    if (clicked) value = !value;
    cur_.back().checked = value;
    const Palette& p = P();
    const Rect box{r.x, r.y + (r.h - 18) * 0.5f, 18, 18};
    if (value) {
        c_.FillRound(box, 5, enabled ? p.accent : p.accent.WithAlpha(0.45f));
        c_.DrawIcon(Icon::Check, box.Inset(2), p.onAccent, 2.2f);
    } else {
        c_.FillRound(box, 5, p.field);
        c_.StrokeRound(box, 5, Hovered(id) ? p.textMuted : p.borderStrong, 1.2f);
    }
    c_.Text(label, {box.Right() + tokens::kSpace3, r.y, r.Right() - box.Right() - tokens::kSpace3, r.h}, {tokens::kTextBody},
            enabled ? p.text : p.textFaint);
    DrawFocusRing(id, box, 5);
    return clicked;
}

void Ui::HandleTextInput(std::uint64_t id, std::wstring& text, FieldState& st, const FieldOptions& opt, bool& changed) {
    auto selMin = [&] { return std::min(st.caret, st.anchor); };
    auto selMax = [&] { return std::max(st.caret, st.anchor); };
    auto eraseSel = [&] {
        if (st.caret == st.anchor) return false;
        text.erase(selMin(), selMax() - selMin());
        st.caret = st.anchor = selMin();
        changed = true;
        return true;
    };
    auto insert = [&](std::wstring_view s) {
        if (opt.readOnly) return;
        eraseSel();
        std::wstring clean;
        for (wchar_t ch : s) {
            if (ch >= 0x20 && ch != 0x7F) clean.push_back(ch);
        }
        const std::size_t room = opt.maxLength > text.size() ? opt.maxLength - text.size() : 0;
        if (clean.size() > room) clean.resize(room);
        if (clean.empty()) return;
        text.insert(st.caret, clean);
        st.caret += clean.size();
        st.anchor = st.caret;
        changed = true;
    };
    for (const auto& e : textEvents_) {
        if (e.type == InputEvent::Type::Char) {
            if (e.ch >= 0x20 && !e.ctrl) insert(std::wstring_view(&e.ch, 1));
            continue;
        }
        const bool shift = e.shift;
        switch (e.vk) {
            case VK_LEFT:
                if (!shift && st.caret != st.anchor) st.caret = selMin();
                else if (st.caret > 0) --st.caret;
                if (!shift) st.anchor = st.caret;
                break;
            case VK_RIGHT:
                if (!shift && st.caret != st.anchor) st.caret = selMax();
                else if (st.caret < text.size()) ++st.caret;
                if (!shift) st.anchor = st.caret;
                break;
            case VK_HOME:
                st.caret = 0;
                if (!shift) st.anchor = 0;
                break;
            case VK_END:
                st.caret = text.size();
                if (!shift) st.anchor = st.caret;
                break;
            case VK_BACK:
                if (opt.readOnly) break;
                if (!eraseSel() && st.caret > 0) {
                    text.erase(st.caret - 1, 1);
                    st.anchor = --st.caret;
                    changed = true;
                }
                break;
            case VK_DELETE:
                if (opt.readOnly) break;
                if (!eraseSel() && st.caret < text.size()) {
                    text.erase(st.caret, 1);
                    changed = true;
                }
                break;
            case VK_RETURN:
                submitted_ = id;
                break;
            case 'A':
                if (e.ctrl) {
                    st.anchor = 0;
                    st.caret = text.size();
                }
                break;
            case 'C':
            case 'X':
                if (e.ctrl && !opt.masked && st.caret != st.anchor && setClipboard) {
                    setClipboard(std::wstring_view(text).substr(selMin(), selMax() - selMin()));
                    if (e.vk == 'X' && !opt.readOnly) eraseSel();
                }
                break;
            case 'V':
                if (e.ctrl && getClipboard) insert(getClipboard());
                break;
            default: break;
        }
    }
    st.caret = std::min(st.caret, text.size());
    st.anchor = std::min(st.anchor, text.size());
}

namespace {

bool WordChar(wchar_t ch) { return std::iswalnum(ch) != 0 || ch == L'_'; }

// [begin, end) of the word (or run of separators) at `pos`, like a Windows edit control.
std::pair<std::size_t, std::size_t> WordAt(std::wstring_view t, std::size_t pos) {
    if (t.empty()) return {0, 0};
    if (pos >= t.size()) pos = t.size() - 1;
    const bool w = WordChar(t[pos]);
    std::size_t a = pos, b = pos + 1;
    while (a > 0 && WordChar(t[a - 1]) == w && (w || t[a - 1] == t[pos])) --a;
    while (b < t.size() && WordChar(t[b]) == w && (w || t[b] == t[pos])) ++b;
    return {a, b};
}

std::size_t NextWordStop(std::wstring_view t, std::size_t pos, int dir) {
    if (dir < 0) {
        while (pos > 0 && !WordChar(t[pos - 1])) --pos;
        while (pos > 0 && WordChar(t[pos - 1])) --pos;
    } else {
        while (pos < t.size() && WordChar(t[pos])) ++pos;
        while (pos < t.size() && !WordChar(t[pos])) ++pos;
    }
    return pos;
}

}  // namespace

void Ui::EditCore(std::uint64_t id, const Rect& elementRect, const Rect& inner, std::wstring& text, std::wstring_view shown,
                  FieldState& st, const FieldOptions& opt, const TextStyle& ts, bool& changed) {
    const bool hasSel = st.caret != st.anchor;
    const bool canCopy = hasSel && !opt.masked;  // a masked secret is never copied by generic shortcuts or menus
    const bool canCut = canCopy && !opt.readOnly;
    const bool canPaste = !opt.readOnly && static_cast<bool>(getClipboard);
    const bool canAll = !text.empty();
    const bool enabled[4] = {canCut, canCopy, canPaste, canAll};
    const std::uint64_t menuId = ContextMenuId(id);
    // A context-menu command picked this frame (previous-frame hit testing, like Select).
    for (int i = 0; i < 4; ++i) {
        const std::uint64_t itemId = ContextItemId(menuId, i);
        if ((clicked_ == itemId || activated_ == itemId) && openPopup_ == menuId) {
            openPopup_ = 0;
            if (!enabled[i]) continue;
            InputEvent ev;
            ev.type = InputEvent::Type::KeyDown;
            ev.ctrl = true;
            ev.vk = static_cast<std::uint32_t>(i == 0 ? 'X' : i == 1 ? 'C' : i == 2 ? 'V' : 'A');
            focus_ = id;
            textEvents_.push_back(ev);
        }
    }
    if (focus_ == id) {
        // Ctrl+Left/Right move by word (handled here so HandleTextInput keeps its simple per-character rules).
        for (auto& e : textEvents_) {
            if (e.type == InputEvent::Type::KeyDown && e.ctrl && (e.vk == VK_LEFT || e.vk == VK_RIGHT)) {
                st.caret = NextWordStop(text, std::min(st.caret, text.size()), e.vk == VK_LEFT ? -1 : 1);
                if (!e.shift) st.anchor = st.caret;
                e.vk = 0;  // consumed
            }
        }
        HandleTextInput(id, text, st, opt, changed);
    }
    // Mouse: click places the caret, Shift+click extends, drag selects, double-click selects a word,
    // triple-click selects everything.
    if (pressedThisFrame_ == id) {
        const std::size_t pos = std::min(c_.HitTestText(shown, ts, mouse_.x - inner.x + st.scrollX), text.size());
        if (clickCount_ >= 3 || (clickCount_ == 2 && opt.masked)) {
            st.anchor = 0;
            st.caret = text.size();
        } else if (clickCount_ == 2) {
            const auto [a, b] = WordAt(text, pos);
            st.anchor = a;
            st.caret = b;
        } else {
            st.caret = pos;
            if (!shiftClick_) st.anchor = pos;
        }
    } else if (active_ == id && mouseDown_ && clickCount_ < 2) {
        st.caret = std::min(c_.HitTestText(shown, ts, mouse_.x - inner.x + st.scrollX), text.size());
    }
    st.caret = std::min(st.caret, text.size());
    st.anchor = std::min(st.anchor, text.size());
    // Context menu.
    if (openPopup_ == menuId && ctxTarget_ == id) {
        static const wchar_t* const kEn[4] = {L"Cut", L"Copy", L"Paste", L"Select all"};
        static const wchar_t* const kPt[4] = {L"Recortar", L"Copiar", L"Colar", L"Selecionar tudo"};
        static const wchar_t* const kKeys[4] = {L"Ctrl+X", L"Ctrl+C", L"Ctrl+V", L"Ctrl+A"};
        const bool pt = CurrentLanguage() == Language::PortugueseBr;
        const float rowH = 32, w = 210;
        Rect menu{ctxPos_.x, ctxPos_.y + 2, w, rowH * 4 + 8};
        if (menu.Right() > params_.viewport.w - 4) menu.x = std::max(4.0f, params_.viewport.w - 4 - w);
        if (menu.Bottom() > params_.viewport.h - 4) menu.y = std::max(4.0f, ctxPos_.y - menu.h - 2);
        (void)elementRect;
        Deferred([this, menu, menuId, rowH, pt, e0 = enabled[0], e1 = enabled[1], e2 = enabled[2], e3 = enabled[3]] {
            const bool en[4] = {e0, e1, e2, e3};
            Element& box = Register(menuId, menu, Role::Group, pt ? L"Menu de texto" : L"Text menu", false);  // keeps the menu open (EndFrame closes unregistered popups)
            box.popupItem = true;
            const Palette& pp = P();
            c_.FillRound(menu.Offset(0, 2), tokens::kRadiusMd, Hex(0x000000, 0.25f));
            c_.FillRound(menu, tokens::kRadiusMd, pp.surfaceRaised);
            c_.StrokeRound(menu, tokens::kRadiusMd, pp.borderStrong, 1.0f);
            for (int i = 0; i < 4; ++i) {
                const Rect row{menu.x + 4, menu.y + 4 + rowH * static_cast<float>(i), menu.w - 8, rowH};
                const std::uint64_t itemId = ContextItemId(menuId, i);
                Element& e = Register(itemId, row, Role::MenuItem, pt ? kPt[i] : kEn[i], false);
                e.popupItem = true;
                e.disabled = !en[i];
                if (en[i] && Hovered(itemId)) c_.FillRound(row, tokens::kRadiusSm, pp.surfaceHover);
                c_.Text(pt ? kPt[i] : kEn[i], {row.x + 10, row.y, row.w - 80, row.h}, {tokens::kTextBody}, en[i] ? pp.text : pp.textFaint);
                c_.Text(kKeys[i], {row.Right() - 70, row.y, 62, row.h}, {tokens::kTextCaption}, pp.textFaint,
                        {HAlign::Right, VAlign::Center, false, false});
            }
        });
    }
}

bool Ui::TextField(std::string_view sid, const Rect& r, std::wstring& text, std::wstring_view placeholder,
                   std::wstring_view name, const FieldOptions& opt) {
    const std::uint64_t id = Id(sid);
    Element& el = Register(id, r, Role::TextField, name.empty() ? placeholder : name, true);
    el.value = opt.masked ? Bullets(text.size()) : text;
    const std::size_t elIndex = cur_.size() - 1;
    const Palette& p = P();
    auto& st = fields_[id];
    bool changed = false;
    const bool focused = focus_ == id;
    const TextStyle ts{tokens::kTextBody, Weight::Regular, opt.mono ? Font::Mono : Font::Text};
    const float padL = tokens::kSpace3 + (opt.leadingIcon != Icon::None ? 26.0f : 0.0f);
    const Rect inner{r.x + padL, r.y, r.w - padL - tokens::kSpace3, r.h};

    {
        const std::wstring before = opt.masked ? Bullets(text.size()) : text;
        EditCore(id, r, inner, text, before, st, opt, ts, changed);
        if (changed) cur_[elIndex].value = opt.masked ? Bullets(text.size()) : text;
    }
    const std::wstring shown = opt.masked ? Bullets(text.size()) : text;
    // Keep the caret visible (long text scrolls horizontally).
    const float caretX = c_.CaretX(shown, ts, st.caret);
    if (caretX - st.scrollX > inner.w - 2) st.scrollX = caretX - inner.w + 2;
    if (caretX - st.scrollX < 0) st.scrollX = caretX;
    const float fullW = c_.Measure(shown, ts).w;
    st.scrollX = std::clamp(st.scrollX, 0.0f, std::max(0.0f, fullW - inner.w + 2));

    const float hover = Animate(id, Hovered(id) ? 1.0f : 0.0f);
    c_.FillRound(r, tokens::kRadiusMd, opt.readOnly ? p.surface : p.field);
    c_.StrokeRound(r, tokens::kRadiusMd, focused ? p.accent : p.border.Mix(p.borderStrong, hover), focused ? 1.6f : 1.0f);
    if (opt.leadingIcon != Icon::None) {
        c_.DrawIcon(opt.leadingIcon, {r.x + tokens::kSpace3, r.y + (r.h - 18) * 0.5f, 18, 18}, p.textFaint);
    }
    c_.PushClip(inner.Intersect(CurrentClip()));
    if (focused && st.caret != st.anchor) {
        const float x0 = c_.CaretX(shown, ts, std::min(st.caret, st.anchor)) - st.scrollX;
        const float x1 = c_.CaretX(shown, ts, std::max(st.caret, st.anchor)) - st.scrollX;
        c_.FillRect({inner.x + x0, r.y + 7, x1 - x0, r.h - 14}, p.accent.WithAlpha(0.32f));
    }
    if (shown.empty()) {
        if (!placeholder.empty()) c_.Text(placeholder, inner, ts, p.textFaint);
    } else {
        c_.Text(shown, {inner.x - st.scrollX, r.y, std::max(fullW + 8, inner.w + st.scrollX), r.h}, ts,
                opt.readOnly ? p.textMuted : p.text, {HAlign::Left, VAlign::Center, false, false});
    }
    if (focused) {  // read-only fields show the caret too, so the user sees where a selection starts
        const std::int64_t phase = (params_.nowUs - caretEpochUs_) / (tokens::kCaretBlinkMs * 1000);
        if (phase % 2 == 0 || params_.reducedMotion) {
            const float x = inner.x + caretX - st.scrollX;
            c_.FillRect({x, r.y + 9, 1.5f, r.h - 18}, opt.readOnly ? p.textMuted : p.text);
        }
        if (!params_.reducedMotion) {
            const std::int64_t nextToggle = caretEpochUs_ + (phase + 1) * tokens::kCaretBlinkMs * 1000;
            RequestRedrawIn(static_cast<int>((nextToggle - params_.nowUs) / 1000) + 1);
        }
    }
    c_.PopClip();
    DrawFocusRing(id, r, tokens::kRadiusMd);
    return changed;
}

void Ui::SelectableText(std::string_view sid, const Rect& r, std::wstring_view text, const TextStyle& style, Color color) {
    const std::uint64_t id = Id(sid);
    Element& el = Register(id, r, Role::TextField, text.empty() ? std::wstring_view(L"—") : text, true);
    el.value = std::wstring(text);
    auto& st = fields_[id];
    std::wstring copy(text);
    FieldOptions opt;
    opt.readOnly = true;
    bool changed = false;
    EditCore(id, r, r, copy, copy, st, opt, style, changed);
    const bool focused = focus_ == id;
    if (!focused) st.scrollX = 0;
    const float caretX = c_.CaretX(copy, style, st.caret);
    if (caretX - st.scrollX > r.w - 2) st.scrollX = caretX - r.w + 2;
    if (caretX - st.scrollX < 0) st.scrollX = caretX;
    const float fullW = c_.Measure(copy, style).w;
    st.scrollX = std::clamp(st.scrollX, 0.0f, std::max(0.0f, fullW - r.w + 2));
    c_.PushClip(r.Intersect(CurrentClip()));
    if (focused && st.caret != st.anchor) {
        const float x0 = c_.CaretX(copy, style, std::min(st.caret, st.anchor)) - st.scrollX;
        const float x1 = c_.CaretX(copy, style, std::max(st.caret, st.anchor)) - st.scrollX;
        c_.FillRect({r.x + x0, r.y + 2, x1 - x0, r.h - 4}, P().accent.WithAlpha(0.32f));
    }
    c_.Text(copy, {r.x - st.scrollX, r.y, std::max(fullW + 8, r.w + st.scrollX), r.h}, style, color, {HAlign::Left, VAlign::Center, false, false});
    c_.PopClip();
    if (focusVisible_) DrawFocusRing(id, r, 4);
}

bool Ui::Slider(std::string_view sid, const Rect& r, float& value, float lo, float hi, std::wstring_view name) {
    const std::uint64_t id = Id(sid);
    Element& el = Register(id, r, Role::Slider, name, true);
    const float before = value;
    const Palette& p = P();
    const Rect track{r.x + 8, r.y + r.h * 0.5f - 2, r.w - 16, 4};
    if (active_ == id && (mouseDown_ || clicked_ == id)) {
        const float t = std::clamp((mouse_.x - track.x) / std::max(track.w, 1.0f), 0.0f, 1.0f);
        value = lo + (hi - lo) * t;
    }
    if (focus_ == id) {
        for (const auto& e : textEvents_) {
            if (e.type != InputEvent::Type::KeyDown) continue;
            const float step = (hi - lo) * 0.05f;
            if (e.vk == VK_LEFT || e.vk == VK_DOWN) value -= step;
            if (e.vk == VK_RIGHT || e.vk == VK_UP) value += step;
        }
    }
    value = std::clamp(value, lo, hi);
    el.value = std::to_wstring(static_cast<int>(std::lround((value - lo) / std::max(hi - lo, 1e-6f) * 100))) + L"%";
    const float t = (value - lo) / std::max(hi - lo, 1e-6f);
    c_.FillRound(track, 2, p.borderStrong);
    c_.FillRound({track.x, track.y, track.w * t, track.h}, 2, p.accent);
    const Point knob{track.x + track.w * t, track.y + 2};
    c_.FillCircle(knob, Hovered(id) || active_ == id ? 8.5f : 7.5f, p.text);
    c_.StrokeCircle(knob, 8, p.accent, 2);
    DrawFocusRing(id, {knob.x - 9, knob.y - 9, 18, 18}, 9);
    return value != before;
}

bool Ui::Segmented(std::string_view sid, const Rect& r, std::span<const std::wstring> options, int& selected,
                   std::wstring_view name) {
    if (options.empty()) return false;
    const int before = selected;
    const Palette& p = P();
    c_.FillRound(r, tokens::kRadiusMd, p.field);
    c_.StrokeRound(r, tokens::kRadiusMd, p.border, 1.0f);
    const float segW = (r.w - 4) / static_cast<float>(options.size());
    PushId(sid);
    for (std::size_t i = 0; i < options.size(); ++i) {
        const std::uint64_t id = Id(std::to_string(i));
        const Rect seg{r.x + 2 + segW * static_cast<float>(i), r.y + 2, segW, r.h - 4};
        std::wstring label = std::wstring(name) + L": " + options[i];
        if (Interact(id, seg, Role::Tab, label, true)) selected = static_cast<int>(i);
        cur_.back().selected = selected == static_cast<int>(i);
        if (focus_ == id) {
            for (const auto& e : textEvents_) {
                if (e.type != InputEvent::Type::KeyDown) continue;
                if (e.vk == VK_LEFT && selected > 0) --selected;
                if (e.vk == VK_RIGHT && selected + 1 < static_cast<int>(options.size())) ++selected;
            }
        }
    }
    for (std::size_t i = 0; i < options.size(); ++i) {
        const std::uint64_t id = Id(std::to_string(i));
        const Rect seg{r.x + 2 + segW * static_cast<float>(i), r.y + 2, segW, r.h - 4};
        const bool sel = selected == static_cast<int>(i);
        if (sel) c_.FillRound(seg, tokens::kRadiusMd - 2, p.accentSoft.WithAlpha(std::min(1.0f, p.accentSoft.a * 1.6f)));
        else if (Hovered(id)) c_.FillRound(seg, tokens::kRadiusMd - 2, p.surfaceHover);
        c_.Text(options[i], seg.Inset(6, 0), {tokens::kTextSmall, sel ? Weight::Semibold : Weight::Medium},
                sel ? p.text : p.textMuted, {HAlign::Center, VAlign::Center, false, true});
        DrawFocusRing(id, seg, tokens::kRadiusMd - 2);
    }
    PopId();
    return selected != before;
}

bool Ui::Select(std::string_view sid, const Rect& r, std::span<const std::wstring> options, int& selected,
                std::wstring_view name) {
    const std::uint64_t id = Id(sid);
    const Palette& p = P();
    const bool open = openPopup_ == id;
    const bool clicked = Interact(id, r, Role::ComboBox, name, !options.empty());
    Element& el = cur_.back();
    if (selected >= 0 && selected < static_cast<int>(options.size())) el.value = options[static_cast<std::size_t>(selected)];
    if (clicked) {
        if (open) {
            openPopup_ = 0;
        } else {
            openPopup_ = id;
            popupIndex_ = std::max(selected, 0);
            popupOpenedThisFrame_ = id;
        }
    }
    const float hover = Animate(id, Hovered(id) ? 1.0f : 0.0f);
    c_.FillRound(r, tokens::kRadiusMd, p.field);
    c_.StrokeRound(r, tokens::kRadiusMd, open ? p.accent : p.border.Mix(p.borderStrong, hover), open ? 1.6f : 1.0f);
    const std::wstring cur = el.value;
    c_.Text(cur, {r.x + tokens::kSpace3, r.y, r.w - tokens::kSpace3 - 34, r.h}, {tokens::kTextBody}, p.text);
    c_.DrawIcon(Icon::ChevronDown, {r.Right() - 28, r.y + (r.h - 16) * 0.5f, 16, 16}, p.textMuted);
    DrawFocusRing(id, r, tokens::kRadiusMd);

    bool changed = false;
    if (openPopup_ == id && popupOpenedThisFrame_ != id) {
        for (const auto& e : textEvents_) {
            if (e.type != InputEvent::Type::KeyDown) continue;
            if (e.vk == VK_DOWN) popupIndex_ = std::min(popupIndex_ + 1, static_cast<int>(options.size()) - 1);
            if (e.vk == VK_UP) popupIndex_ = std::max(popupIndex_ - 1, 0);
            if (e.vk == VK_RETURN || e.vk == VK_SPACE) {
                if (selected != popupIndex_) changed = true;
                selected = popupIndex_;
                openPopup_ = 0;
            }
        }
    }
    if (openPopup_ == id) {
        const float rowH = 34;
        const float listH = std::min(static_cast<float>(options.size()) * rowH + 8, 320.0f);
        const bool below = r.Bottom() + 4 + listH <= params_.viewport.h || r.y - 4 - listH < 0;
        const Rect list{r.x, below ? r.Bottom() + 4 : r.y - 4 - listH, std::max(r.w, 180.0f), listH};
        std::vector<std::wstring> opts(options.begin(), options.end());
        const std::uint64_t popupId = id;
        // Selection by mouse happens now (same frame) using previous-frame hit testing.
        for (std::size_t i = 0; i < opts.size(); ++i) {
            const std::uint64_t itemId = (popupId ^ (0x51ED2701ull * (i + 1))) | 1;
            if (clicked_ == itemId || activated_ == itemId) {
                if (selected != static_cast<int>(i)) changed = true;
                selected = static_cast<int>(i);
                openPopup_ = 0;
            }
        }
        if (openPopup_ == id) {
            const int hiIdx = popupIndex_;
            Deferred([this, list, opts = std::move(opts), popupId, hiIdx, rowH, sel = selected] {
                const Palette& pp = P();
                c_.FillRound(list.Offset(0, 2), tokens::kRadiusMd, Hex(0x000000, 0.25f));
                c_.FillRound(list, tokens::kRadiusMd, pp.surfaceRaised);
                c_.StrokeRound(list, tokens::kRadiusMd, pp.borderStrong, 1.0f);
                for (std::size_t i = 0; i < opts.size(); ++i) {
                    const Rect row{list.x + 4, list.y + 4 + rowH * static_cast<float>(i), list.w - 8, rowH};
                    if (row.Bottom() > list.Bottom()) break;
                    const std::uint64_t itemId = (popupId ^ (0x51ED2701ull * (i + 1))) | 1;
                    Element& e = Register(itemId, row, Role::MenuItem, opts[i], false);
                    e.popupItem = true;
                    e.selected = static_cast<int>(i) == sel;
                    if (Hovered(itemId) || static_cast<int>(i) == hiIdx) c_.FillRound(row, tokens::kRadiusSm, pp.surfaceHover);
                    if (static_cast<int>(i) == sel) c_.DrawIcon(Icon::Check, {row.Right() - 26, row.y + 9, 16, 16}, pp.accent);
                    c_.Text(opts[i], {row.x + 10, row.y, row.w - 40, row.h}, {tokens::kTextBody}, pp.text);
                }
            });
        }
    }
    return changed;
}

bool Ui::Card(std::string_view sid, const Rect& r, std::wstring_view name, bool selected, Role role, float radius) {
    const std::uint64_t id = Id(sid);
    bool pressed = false;
    const bool clicked = Interact(id, r, role, name, true, &pressed);
    cur_.back().selected = selected;
    const Palette& p = P();
    const float hover = Animate(id, Hovered(id) ? 1.0f : 0.0f);
    c_.FillRound(r, radius, pressed ? p.surfacePressed : p.surface.Mix(p.surfaceHover, hover));
    c_.StrokeRound(r, radius, selected ? p.accent : p.border.Mix(p.borderStrong, hover), selected ? 1.6f : 1.0f);
    DrawFocusRing(id, r, radius);
    return clicked;
}

bool Ui::Link(std::string_view sid, const Rect& r, std::wstring_view label, const TextStyle& style) {
    const std::uint64_t id = Id(sid);
    const bool clicked = Interact(id, r, Role::Link, label, true);
    const Palette& p = P();
    const bool hov = Hovered(id);
    c_.Text(label, r, style, hov ? p.accentHover : p.accent);
    if (hov) {
        const float w = std::min(c_.Measure(label, style).w, r.w);
        c_.FillRect({r.x, r.y + r.h * 0.5f + style.size * 0.62f, w, 1}, p.accentHover);
    }
    DrawFocusRing(id, r, 4);
    return clicked;
}

// ---------------------------------------------------------------------------- static
void Ui::Panel(const Rect& r, float radius, bool raised) {
    const Palette& p = P();
    c_.FillRound(r, radius, raised ? p.surfaceRaised : p.surface);
    c_.StrokeRound(r, radius, p.border, 1.0f);
}

void Ui::Heading(const Rect& r, std::wstring_view text, float size) {
    Element& e = Register(Id("h") ^ static_cast<std::uint64_t>(std::hash<std::wstring_view>{}(text)), r, Role::Heading, text, false);
    (void)e;
    c_.Text(text, r, {size, Weight::Semibold, Font::Display}, P().text);
}

void Ui::Label(const Rect& r, std::wstring_view text, const TextStyle& style, Color color, const TextOptions& opt) {
    c_.Text(text, r, style, color, opt);
}

float Ui::BadgeWidth(std::wstring_view text, Icon icon, float height) {
    const float iconW = icon != Icon::None ? height * 0.6f + 6 : 0;
    return c_.Measure(text, {tokens::kTextCaption, Weight::Semibold}).w + iconW + 20 + (height - 24) * 0.5f;
}

float Ui::Badge(float x, float y, std::wstring_view text, Color fg, Color bg, Icon icon, float height) {
    const float w = BadgeWidth(text, icon, height);
    const Rect r{x, y, w, height};
    c_.FillRound(r, height * 0.5f, bg);
    float tx = x + 10;
    if (icon != Icon::None) {
        const float is = height * 0.6f;
        c_.DrawIcon(icon, {tx, y + (height - is) * 0.5f, is, is}, fg, 1.8f);
        tx += is + 6;
    }
    c_.Text(text, {tx, y, r.Right() - tx - 6, height}, {tokens::kTextCaption, Weight::Semibold}, fg);
    return w;
}

void Ui::StatusDot(Point c, Color color, float radius) {
    c_.FillCircle(c, radius + 3, color.WithAlpha(0.18f));
    c_.FillCircle(c, radius, color);
}

void Ui::Spinner(Point c, float radius, Color color) {
    c_.StrokeCircle(c, radius, color.WithAlpha(0.18f), 3);
    float start = 0;
    if (!params_.reducedMotion) {
        start = static_cast<float>((params_.nowUs / 1000) % 1000) * 0.36f;
        RequestRedrawIn(tokens::kSpinnerFrameMs);
    }
    c_.Arc(c, radius, start - 90, 100, color, 3);
}

void Ui::ProgressBar(const Rect& r, float t, Color color) {
    c_.FillRound(r, r.h * 0.5f, P().borderStrong);
    c_.FillRound({r.x, r.y, r.w * std::clamp(t, 0.0f, 1.0f), r.h}, r.h * 0.5f, color);
}

void Ui::Divider(float x0, float x1, float y) { c_.FillRect({x0, y, x1 - x0, 1}, P().border); }

void Ui::Placeholder(const Rect& r, std::wstring_view title, float radius) {
    const Palette& p = P();
    c_.FillRoundVertical(r, radius, p.accent.WithAlpha(0.28f).Mix(p.surfaceRaised, 0.35f), p.surfaceRaised);
    std::wstring initials;
    bool take = true;
    for (wchar_t ch : title) {
        if (iswalnum(ch) && take && initials.size() < 2) {
            initials.push_back(static_cast<wchar_t>(towupper(ch)));
            take = false;
        } else if (ch == L' ' || ch == L'-' || ch == L':') {
            take = true;
        }
    }
    c_.Text(initials.empty() ? std::wstring(L"?") : initials, r, {std::min(r.h * 0.38f, 48.0f), Weight::Bold, Font::Display},
            p.text.WithAlpha(0.55f), {HAlign::Center, VAlign::Center, false, false});
}

// ---------------------------------------------------------------------------- containers
float Ui::BeginScroll(std::string_view sid, const Rect& viewport) {
    const std::uint64_t id = Id(sid);
    Element& area = Register(id, viewport, Role::Group, L"", false);
    area.scrollArea = true;
    auto& st = scrolls_[id];
    st.viewportH = viewport.h;
    for (const auto& [target, notches] : wheelEvents_) {
        if (target == id) st.offset -= notches * 64.0f;
    }
    st.offset = std::clamp(st.offset, 0.0f, std::max(0.0f, st.content - viewport.h));
    scrollStack_.push_back({id, viewport});
    c_.PushClip(CurrentClip());
    return st.offset;
}

void Ui::EndScroll(float contentHeight) {
    if (scrollStack_.empty()) return;
    const ScrollFrame sf = scrollStack_.back();
    c_.PopClip();
    scrollStack_.pop_back();
    auto& st = scrolls_[sf.id];
    if (contentHeight > 0) st.content = contentHeight;
    st.offset = std::clamp(st.offset, 0.0f, std::max(0.0f, st.content - sf.viewport.h));
    if (st.content > sf.viewport.h + 1) {
        const float trackH = sf.viewport.h - 8;
        const float thumbH = std::max(32.0f, trackH * sf.viewport.h / st.content);
        const float t = st.offset / std::max(1.0f, st.content - sf.viewport.h);
        const Rect thumb{sf.viewport.Right() - 7, sf.viewport.y + 4 + (trackH - thumbH) * t, 4, thumbH};
        const bool over = sf.viewport.Contains(mouse_);
        c_.FillRound(thumb, 2, P().textFaint.WithAlpha(over ? 0.55f : 0.28f));
    }
}

void Ui::ScrollTo(std::string_view sid, float offset) { scrolls_[Id(sid)].offset = std::max(0.0f, offset); }

void Ui::BeginModal(std::string_view sid) {
    modalStart_ = cur_.size();
    Element& b = Register(Id(sid), {0, 0, params_.viewport.w, params_.viewport.h}, Role::Group, L"", false);
    b.blocker = true;
    c_.FillRect({0, 0, params_.viewport.w, params_.viewport.h}, P().scrim);
}

void Ui::EndModal() {}

}  // namespace orbit::ui

namespace orbit::ui {

void Ui::DrawTooltip(const TruncatedText& tip) {
    const TextStyle style{tokens::kTextSmall, Weight::Regular, Font::Text};
    constexpr float kPad = tokens::kSpace2;
    constexpr float kMargin = tokens::kSpace2;
    const Size vp = params_.viewport;
    const float maxText = std::max(40.0f, std::min(440.0f, vp.w - 2.0f * (kMargin + kPad)));
    Size text = c_.Measure(tip.full, style, maxText, true);
    text.w = std::min(std::ceil(text.w) + 1.0f, maxText);
    Rect box = PlaceTooltip({text.w + 2.0f * kPad, text.h + 2.0f * kPad}, tip.rect, mouse_, vp, kMargin);
    if (box.w < text.w + 2.0f * kPad - 0.5f) {  // narrower window: re-wrap to the clamped width
        text = c_.Measure(tip.full, style, std::max(1.0f, box.w - 2.0f * kPad), true);
        box = PlaceTooltip({box.w, text.h + 2.0f * kPad}, tip.rect, mouse_, vp, kMargin);
    }
    tooltipText_ = tip.full;
    tooltipRect_ = box;
    c_.FillRound(box, tokens::kRadiusSm, params_.palette.surfaceRaised);
    c_.StrokeRound(box, tokens::kRadiusSm, params_.palette.borderStrong, 1.0f);
    TextOptions opt;
    opt.h = HAlign::Left;
    opt.v = VAlign::Top;
    opt.wrap = true;
    opt.ellipsis = false;
    c_.Text(tip.full, box.Inset(kPad), style, params_.palette.text, opt);
}

}  // namespace orbit::ui
