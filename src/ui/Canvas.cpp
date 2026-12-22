#include "ui/Canvas.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <format>

namespace orbit::ui {

Rect Rect::Intersect(const Rect& o) const noexcept {
    const float l = std::max(x, o.x), t = std::max(y, o.y);
    const float r = std::min(Right(), o.Right()), b = std::min(Bottom(), o.Bottom());
    return {l, t, std::max(0.0f, r - l), std::max(0.0f, b - t)};
}

namespace {

constexpr std::size_t kMaxLayouts = 768;

D2D1_RECT_F ToD2D(const Rect& r) { return D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h); }
D2D1_COLOR_F ToD2D(Color c) { return D2D1::ColorF(c.r, c.g, c.b, c.a); }

bool HasFamily(IDWriteFactory* f, const wchar_t* name) {
    ComPtr<IDWriteFontCollection> sys;
    if (FAILED(f->GetSystemFontCollection(&sys, FALSE))) return false;
    UINT32 index = 0;
    BOOL exists = FALSE;
    return SUCCEEDED(sys->FindFamilyName(name, &index, &exists)) && exists;
}

std::uint32_t PackColor(Color c) {
    auto q = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return (q(c.r) << 24) | (q(c.g) << 16) | (q(c.b) << 8) | q(c.a);
}

// Icon paths: absolute commands on a 24x24 grid.
//   M x y | L x y | H x | V y | C x1 y1 x2 y2 x y | A rx ry rot large sweep x y | Z | O cx cy r (circle)
// Stroked with round caps/joins; a leading 'F' marks a filled icon.
std::string_view IconPath(Icon icon) {
    switch (icon) {
        case Icon::Home: return "M3 10.5 L12 3 L21 10.5 M5 9 V20 H19 V9 M10 20 V14 H14 V20";
        case Icon::Library: return "M4 4 H10 V10 H4 Z M14 4 H20 V10 H14 Z M4 14 H10 V20 H4 Z M14 14 H20 V20 H14 Z";
        case Icon::Monitor: return "M3 5 H21 V16 H3 Z M8 20 H16 M12 16 V20";
        case Icon::Settings:
            return "O12 12 3 O12 12 7 M12 2 V5 M12 19 V22 M2 12 H5 M19 12 H22 M4.9 4.9 L7.05 7.05 M16.95 16.95 L19.1 19.1 "
                   "M4.9 19.1 L7.05 16.95 M16.95 7.05 L19.1 4.9";
        case Icon::Activity: return "M2 12 H6 L9 4 L15 20 L18 12 H22";
        case Icon::Play: return "FM7 4.5 L19.5 12 L7 19.5 Z";
        case Icon::Pause: return "FM6.5 5 H10 V19 H6.5 Z M14 5 H17.5 V19 H14 Z";
        case Icon::Plus: return "M12 5 V19 M5 12 H19";
        case Icon::Link:
            return "M10 14 L14 10 M8.5 11.5 L6 14 A3.5 3.5 0 0 0 11 19 L13.5 16.5 M15.5 12.5 L18 10 A3.5 3.5 0 0 0 13 5 "
                   "L10.5 7.5";
        case Icon::Trash: return "M4 7 H20 M9 7 V4 H15 V7 M6 7 L7 20 H17 L18 7 M10 11 V16 M14 11 V16";
        case Icon::Search: return "O11 11 6.5 M16 16 L21 21";
        case Icon::ChevronLeft: return "M15 5 L8 12 L15 19";
        case Icon::ChevronRight: return "M9 5 L16 12 L9 19";
        case Icon::ChevronDown: return "M5 9 L12 16 L19 9";
        case Icon::Close: return "M6 6 L18 18 M18 6 L6 18";
        case Icon::Fullscreen: return "M4 9 V4 H9 M15 4 H20 V9 M20 15 V20 H15 M9 20 H4 V15";
        case Icon::ExitFullscreen: return "M9 4 V9 H4 M20 9 H15 V4 M15 20 V15 H20 M4 15 H9 V20";
        case Icon::Volume: return "M4 9 H8 L13 5 V19 L8 15 H4 Z M16.5 9 A4 4 0 0 1 16.5 15 M19 6.5 A7.5 7.5 0 0 1 19 17.5";
        case Icon::VolumeMute: return "M4 9 H8 L13 5 V19 L8 15 H4 Z M16 9.5 L21 14.5 M21 9.5 L16 14.5";
        case Icon::MicOff:
            return "M9 6 A3 3 0 0 1 15 6 V11 A3 3 0 0 1 9 11 Z M5.5 11 A6.5 6.5 0 0 0 18.5 11 M12 17.5 V21 M3 3 L21 21";
        case Icon::Mouse: return "M7 9 A5 5 0 0 1 17 9 V15 A5 5 0 0 1 7 15 Z M12 4 V9";
        case Icon::Keyboard:
            return "M2.5 6 H21.5 V18 H2.5 Z M6 10 H6.01 M10 10 H10.01 M14 10 H14.01 M18 10 H18.01 M7 14 H17";
        case Icon::Shield: return "M12 3 L20 6 V11 C20 16 16.5 19.5 12 21 C7.5 19.5 4 16 4 11 V6 Z M9 12 L11 14 L15 10";
        case Icon::Wifi:
            return "M2 8.5 A15 15 0 0 1 22 8.5 M5 12 A10.5 10.5 0 0 1 19 12 M8.5 15.5 A5 5 0 0 1 15.5 15.5 M12 19.5 H12.01";
        case Icon::WifiOff:
            return "M2 8.5 A15 15 0 0 1 22 8.5 M5 12 A10.5 10.5 0 0 1 19 12 M8.5 15.5 A5 5 0 0 1 15.5 15.5 M12 19.5 H12.01 "
                   "M3 3 L21 21";
        case Icon::Refresh: return "M20 11 A8 8 0 1 0 18 17 M20 5 V11 H14";
        case Icon::Disconnect: return "M10 4 H5 V20 H10 M15 8 L19 12 L15 16 M19 12 H9";
        case Icon::Check: return "M5 12.5 L10 17.5 L19 7";
        case Icon::Alert: return "M12 3 L22 20 H2 Z M12 9 V13.5 M12 17 H12.01";
        case Icon::Info: return "O12 12 9 M12 11 V16.5 M12 7.5 H12.01";
        case Icon::Gamepad:
            return "M6 8 H18 A4 4 0 0 1 22 12 V14 A3 3 0 0 1 16.5 15.5 L15.5 14 H8.5 L7.5 15.5 A3 3 0 0 1 2 14 V12 A4 4 0 0 "
                   "1 6 8 Z M7 11 V13 M6 12 H8 M15.5 11.5 H15.51 M18 12.5 H18.01";
        case Icon::Cpu:
            return "M6 6 H18 V18 H6 Z M9.5 9.5 H14.5 V14.5 H9.5 Z M9 2.5 V6 M15 2.5 V6 M9 18 V21.5 M15 18 V21.5 M2.5 9 H6 "
                   "M2.5 15 H6 M18 9 H21.5 M18 15 H21.5";
        case Icon::Copy: return "M9 9 H20 V20 H9 Z M5 15 H4 V4 H15 V5";
        case Icon::Edit: return "M4 20 H8 L19 9 L15 5 L4 16 Z M13 7 L17 11";
        case Icon::Stop: return "FM6 6 H18 V18 H6 Z";
        case Icon::Users:
            return "O9 8 3.5 M2.5 20 A6.5 6.5 0 0 1 15.5 20 M16 4.5 A3.5 3.5 0 0 1 16 11.5 M18 14 A6.5 6.5 0 0 1 21.5 20";
        case Icon::Key: return "O8 15 4 M11 12 L20 3 M16 7 L19 10 M18 5 L21 8";
        case Icon::Folder: return "M3 6 H9 L11 8 H21 V19 H3 Z";
        case Icon::Menu: return "M4 6 H20 M4 12 H20 M4 18 H20";
        case Icon::Sort: return "M7 4 V20 M3 8 L7 4 L11 8 M17 20 V4 M13 16 L17 20 L21 16";
        case Icon::Download: return "M12 4 V15 M7 10.5 L12 15.5 L17 10.5 M5 20 H19";
        case Icon::Clock: return "O12 12 9 M12 7 V12 L15.5 14";
        case Icon::Power: return "M12 3 V12 M6.5 6.5 A8 8 0 1 0 17.5 6.5";
        case Icon::Eye: return "M2 12 C5 6.5 19 6.5 22 12 C19 17.5 5 17.5 2 12 Z O12 12 3";
        case Icon::Lock: return "M5 11 H19 V20 H5 Z M8 11 V7.5 A4 4 0 0 1 16 7.5 V11";
        case Icon::Globe: return "O12 12 9 M3 12 H21 M12 3 C8.5 7 8.5 17 12 21 M12 3 C15.5 7 15.5 17 12 21";
        case Icon::Sun:
            return "O12 12 4 M12 2.5 V4.5 M12 19.5 V21.5 M2.5 12 H4.5 M19.5 12 H21.5 M5.3 5.3 L6.7 6.7 M17.3 17.3 L18.7 18.7 "
                   "M5.3 18.7 L6.7 17.3 M17.3 6.7 L18.7 5.3";
        case Icon::Moon: return "M20 14.5 A8.5 8.5 0 1 1 9.5 4 A6.5 6.5 0 0 0 20 14.5 Z";
        default: return "";
    }
}

class PathBuilder {
public:
    PathBuilder(ID2D1GeometrySink* sink, bool filled) : sink_(sink), filled_(filled) {}
    void Move(float x, float y) {
        EndOpen();
        sink_->BeginFigure(D2D1::Point2F(x, y), filled_ ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
        open_ = true;
        cx_ = x;
        cy_ = y;
    }
    void LineTo(float x, float y) {
        sink_->AddLine(D2D1::Point2F(x, y));
        cx_ = x;
        cy_ = y;
    }
    void Cubic(float x1, float y1, float x2, float y2, float x, float y) {
        sink_->AddBezier(D2D1::BezierSegment(D2D1::Point2F(x1, y1), D2D1::Point2F(x2, y2), D2D1::Point2F(x, y)));
        cx_ = x;
        cy_ = y;
    }
    void ArcTo(float rx, float ry, float rot, bool large, bool sweep, float x, float y) {
        sink_->AddArc(D2D1::ArcSegment(D2D1::Point2F(x, y), D2D1::SizeF(rx, ry), rot,
                                       sweep ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                       large ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
        cx_ = x;
        cy_ = y;
    }
    void Close() {
        if (open_) sink_->EndFigure(D2D1_FIGURE_END_CLOSED);
        open_ = false;
    }
    void EndOpen() {
        if (open_) sink_->EndFigure(D2D1_FIGURE_END_OPEN);
        open_ = false;
    }
    float cx_ = 0, cy_ = 0;

private:
    ID2D1GeometrySink* sink_;
    bool filled_;
    bool open_ = false;
};

void BuildIconPath(std::string_view path, ID2D1GeometrySink* sink, bool filled) {
    PathBuilder pb(sink, filled);
    std::size_t i = 0;
    auto skipWs = [&] {
        while (i < path.size() && (path[i] == ' ' || path[i] == ',')) ++i;
    };
    auto num = [&]() -> float {
        skipWs();
        const char* begin = path.data() + i;
        char* end = nullptr;
        const float v = std::strtof(begin, &end);
        i += static_cast<std::size_t>(end - begin);
        return v;
    };
    while (i < path.size()) {
        skipWs();
        if (i >= path.size()) break;
        const char cmd = path[i++];
        switch (cmd) {
            case 'M': { const float x = num(), y = num(); pb.Move(x, y); break; }
            case 'L': { const float x = num(), y = num(); pb.LineTo(x, y); break; }
            case 'H': { const float x = num(); pb.LineTo(x, pb.cy_); break; }
            case 'V': { const float y = num(); pb.LineTo(pb.cx_, y); break; }
            case 'C': {
                const float x1 = num(), y1 = num(), x2 = num(), y2 = num(), x = num(), y = num();
                pb.Cubic(x1, y1, x2, y2, x, y);
                break;
            }
            case 'A': {
                const float rx = num(), ry = num(), rot = num(), large = num(), sweep = num(), x = num(), y = num();
                pb.ArcTo(rx, ry, rot, large != 0, sweep != 0, x, y);
                break;
            }
            case 'Z': pb.Close(); break;
            case 'O': {
                const float cx = num(), cy = num(), r = num();
                pb.Move(cx - r, cy);
                pb.ArcTo(r, r, 0, true, true, cx + r, cy);
                pb.ArcTo(r, r, 0, true, true, cx - r, cy);
                pb.Close();
                break;
            }
            default: break;  // unknown token: skip
        }
    }
    pb.EndOpen();
}

}  // namespace

Canvas::Canvas() {
    if (FAILED(::DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                     reinterpret_cast<IUnknown**>(dwrite_.GetAddressOf())))) {
        dwrite_.Reset();
        return;
    }
    textFamily_ = HasFamily(dwrite_.Get(), L"Segoe UI Variable Text") ? L"Segoe UI Variable Text" : L"Segoe UI";
    displayFamily_ = HasFamily(dwrite_.Get(), L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    monoFamily_ = HasFamily(dwrite_.Get(), L"Cascadia Mono") ? L"Cascadia Mono" : L"Consolas";
}

Canvas::~Canvas() = default;

void Canvas::Begin(ID2D1DeviceContext* dc) {
    dc_ = dc;
    clipDepth_ = 0;
    truncated_.clear();
    clipStack_.clear();
    orderTag_ = 0;
    if (!dc_) return;
    ComPtr<ID2D1Factory> f;
    dc_->GetFactory(&f);
    if (f.Get() != factory_.Get()) {
        factory_ = f;
        icons_.clear();
        roundStroke_.Reset();
    }
    if (brushOwner_.Get() != dc_) {
        brush_.Reset();
        gradients_.clear();
        brushOwner_ = dc_;
    }
}

void Canvas::End() {
    while (clipDepth_ > 0) PopClip();
    dc_ = nullptr;
}

ID2D1SolidColorBrush* Canvas::Brush(Color c) {
    if (!dc_) return nullptr;
    if (!brush_) {
        if (FAILED(dc_->CreateSolidColorBrush(ToD2D(c), &brush_))) return nullptr;
    } else {
        brush_->SetColor(ToD2D(c));
    }
    return brush_.Get();
}

void Canvas::Clear(Color c) {
    if (dc_) dc_->Clear(ToD2D(c));
}

void Canvas::FillRect(const Rect& r, Color c) {
    if (auto* b = Brush(c)) dc_->FillRectangle(ToD2D(r), b);
}

void Canvas::FillRound(const Rect& r, float radius, Color c) {
    if (r.w <= 0 || r.h <= 0) return;
    radius = std::min({radius, r.w * 0.5f, r.h * 0.5f});
    if (auto* b = Brush(c)) dc_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(r), radius, radius), b);
}

void Canvas::StrokeRound(const Rect& r, float radius, Color c, float width) {
    if (r.w <= 0 || r.h <= 0) return;
    const Rect in = r.Inset(width * 0.5f);
    radius = std::max(0.0f, std::min({radius, in.w * 0.5f, in.h * 0.5f}));
    if (auto* b = Brush(c)) dc_->DrawRoundedRectangle(D2D1::RoundedRect(ToD2D(in), radius, radius), b, width);
}

void Canvas::FillRoundVertical(const Rect& r, float radius, Color top, Color bottom) {
    if (!dc_ || r.w <= 0 || r.h <= 0) return;
    const std::uint64_t key = (static_cast<std::uint64_t>(PackColor(top)) << 32) | PackColor(bottom);
    auto& stops = gradients_[key];
    if (!stops) {
        const D2D1_GRADIENT_STOP gs[2] = {{0.0f, ToD2D(top)}, {1.0f, ToD2D(bottom)}};
        if (FAILED(dc_->CreateGradientStopCollection(gs, 2, &stops))) return;
    }
    ComPtr<ID2D1LinearGradientBrush> lg;
    if (FAILED(dc_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.x, r.y), D2D1::Point2F(r.x, r.y + r.h)), stops.Get(), &lg))) {
        return;
    }
    radius = std::min({radius, r.w * 0.5f, r.h * 0.5f});
    dc_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(r), radius, radius), lg.Get());
}

void Canvas::FillRectHorizontal(const Rect& r, Color left, Color right) {
    if (!dc_ || r.w <= 0 || r.h <= 0) return;
    const std::uint64_t key = ((static_cast<std::uint64_t>(PackColor(left)) << 32) | PackColor(right)) ^ 0x9E3779B97F4A7C15ull;
    auto& stops = gradients_[key];
    if (!stops) {
        const D2D1_GRADIENT_STOP gs[2] = {{0.0f, ToD2D(left)}, {1.0f, ToD2D(right)}};
        if (FAILED(dc_->CreateGradientStopCollection(gs, 2, &stops))) return;
    }
    ComPtr<ID2D1LinearGradientBrush> lg;
    if (FAILED(dc_->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(r.x, r.y), D2D1::Point2F(r.x + r.w, r.y)), stops.Get(), &lg))) {
        return;
    }
    dc_->FillRectangle(ToD2D(r), lg.Get());
}

void Canvas::FillCircle(Point c, float radius, Color col) {
    if (auto* b = Brush(col)) dc_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y), radius, radius), b);
}

void Canvas::StrokeCircle(Point c, float radius, Color col, float width) {
    if (auto* b = Brush(col)) dc_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y), radius, radius), b, width);
}

void Canvas::Line(Point a, Point b, Color c, float width) {
    if (auto* br = Brush(c)) dc_->DrawLine(D2D1::Point2F(a.x, a.y), D2D1::Point2F(b.x, b.y), br, width);
}

void Canvas::Arc(Point c, float radius, float startDeg, float sweepDeg, Color col, float width) {
    if (!dc_ || !factory_) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory_->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return;
    constexpr float kPi = 3.14159265f;
    const float a0 = startDeg * kPi / 180.0f, a1 = (startDeg + sweepDeg) * kPi / 180.0f;
    sink->BeginFigure(D2D1::Point2F(c.x + radius * std::cos(a0), c.y + radius * std::sin(a0)), D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(c.x + radius * std::cos(a1), c.y + radius * std::sin(a1)),
                                  D2D1::SizeF(radius, radius), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                  std::fabs(sweepDeg) > 180 ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    if (FAILED(sink->Close())) return;
    ComPtr<ID2D1StrokeStyle> style;
    factory_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND),
                                nullptr, 0, &style);
    if (auto* b = Brush(col)) dc_->DrawGeometry(geo.Get(), b, width, style.Get());
}

IDWriteTextFormat* Canvas::Format(const TextStyle& style, const TextOptions& opt) {
    if (!dwrite_) return nullptr;
    const std::uint64_t key = (static_cast<std::uint64_t>(style.size * 4.0f) << 32) |
                              (static_cast<std::uint64_t>(style.weight) << 16) |
                              (static_cast<std::uint64_t>(style.font) << 12) | (static_cast<std::uint64_t>(opt.h) << 8) |
                              (static_cast<std::uint64_t>(opt.v) << 4) | (opt.wrap ? 2u : 0u) | (opt.ellipsis ? 1u : 0u);
    auto& f = formats_[key];
    if (!f) {
        const std::wstring& family =
            style.font == Font::Mono ? monoFamily_ : (style.font == Font::Display ? displayFamily_ : textFamily_);
        if (FAILED(dwrite_->CreateTextFormat(family.c_str(), nullptr, static_cast<DWRITE_FONT_WEIGHT>(style.weight),
                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, style.size, L"",
                                             &f))) {
            formats_.erase(key);
            return nullptr;
        }
        f->SetTextAlignment(opt.h == HAlign::Center ? DWRITE_TEXT_ALIGNMENT_CENTER
                            : opt.h == HAlign::Right ? DWRITE_TEXT_ALIGNMENT_TRAILING
                                                     : DWRITE_TEXT_ALIGNMENT_LEADING);
        f->SetParagraphAlignment(opt.v == VAlign::Center ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER
                                 : opt.v == VAlign::Bottom ? DWRITE_PARAGRAPH_ALIGNMENT_FAR
                                                           : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        f->SetWordWrapping(opt.wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
        if (opt.ellipsis) {
            if (!ellipsis_) dwrite_->CreateEllipsisTrimmingSign(f.Get(), &ellipsis_);
            DWRITE_TRIMMING trim{opt.wrap ? DWRITE_TRIMMING_GRANULARITY_WORD : DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            f->SetTrimming(&trim, ellipsis_.Get());
        }
    }
    return f.Get();
}

IDWriteTextLayout* Canvas::Layout(std::wstring_view text, const TextStyle& style, const TextOptions& opt, float w, float h) {
    IDWriteTextFormat* fmt = Format(style, opt);
    if (!fmt) return nullptr;
    std::wstring key;
    key.reserve(text.size() + 48);
    key.append(text);
    key += std::format(L"\x1f{:.1f}|{}|{}|{}|{}|{}|{}|{:.1f}|{:.1f}", style.size, static_cast<int>(style.weight),
                       static_cast<int>(style.font), static_cast<int>(opt.h), static_cast<int>(opt.v), opt.wrap ? 1 : 0,
                       opt.ellipsis ? 1 : 0, w, h);
    if (auto it = layouts_.find(key); it != layouts_.end()) {
        layoutLru_.splice(layoutLru_.begin(), layoutLru_, it->second.lru);
        return it->second.layout.Get();
    }
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwrite_->CreateTextLayout(text.data(), static_cast<UINT32>(text.size()), fmt, std::max(w, 1.0f),
                                         std::max(h, 1.0f), &layout))) {
        return nullptr;
    }
    layoutLru_.push_front(key);
    layouts_.emplace(std::move(key), LayoutEntry{layout, layoutLru_.begin()});
    while (layoutLru_.size() > kMaxLayouts) {
        layouts_.erase(layoutLru_.back());
        layoutLru_.pop_back();
    }
    return layout.Get();
}

void Canvas::Text(std::wstring_view text, const Rect& r, const TextStyle& style, Color c, const TextOptions& opt) {
    if (!dc_ || text.empty() || r.w <= 0 || r.h <= 0) return;
    if (auto* layout = Layout(text, style, opt, r.w, r.h)) {
        if (auto* b = Brush(c)) dc_->DrawTextLayout(D2D1::Point2F(r.x, r.y), layout, b, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }
    // R5.4.1: remember texts cut with an ellipsis so the UI can show them whole in a hover tooltip. No glyph is
    // wider than ~1.1 em, so shorter strings that cannot overflow skip the measurement.
    if (opt.ellipsis && (opt.wrap || static_cast<float>(text.size()) * style.size * 1.1f > r.w)) {
        const Size natural = opt.wrap ? Measure(text, style, r.w, true) : Measure(text, style);
        if (IsTextTruncated(natural.w, natural.h, r.w, r.h, opt.wrap) && truncated_.size() < 512) {
            truncated_.push_back(TruncatedText{r, clipStack_.empty() ? r : r.Intersect(clipStack_.back()), std::wstring(text), orderTag_});
        }
    }
}

Size Canvas::Measure(std::wstring_view text, const TextStyle& style, float maxWidth, bool wrap) {
    if (text.empty()) {
        return {0, style.size * 1.33f};
    }
    TextOptions opt;
    opt.v = VAlign::Top;
    opt.wrap = wrap;
    opt.ellipsis = false;
    auto* layout = Layout(text, style, opt, maxWidth, 100000.0f);
    if (!layout) return {static_cast<float>(text.size()) * style.size * 0.55f, style.size * 1.33f};
    DWRITE_TEXT_METRICS m{};
    layout->GetMetrics(&m);
    return {m.widthIncludingTrailingWhitespace, m.height};
}

std::size_t Canvas::HitTestText(std::wstring_view text, const TextStyle& style, float x) {
    if (text.empty()) return 0;
    TextOptions opt;
    opt.v = VAlign::Top;
    opt.ellipsis = false;
    auto* layout = Layout(text, style, opt, 100000.0f, 1000.0f);
    if (!layout) return text.size();
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS m{};
    layout->HitTestPoint(x, 1.0f, &trailing, &inside, &m);
    std::size_t pos = m.textPosition + (trailing ? 1u : 0u);
    return std::min(pos, text.size());
}

float Canvas::CaretX(std::wstring_view text, const TextStyle& style, std::size_t index) {
    if (text.empty() || index == 0) return 0;
    TextOptions opt;
    opt.v = VAlign::Top;
    opt.ellipsis = false;
    auto* layout = Layout(text, style, opt, 100000.0f, 1000.0f);
    if (!layout) return 0;
    float px = 0, py = 0;
    DWRITE_HIT_TEST_METRICS m{};
    layout->HitTestTextPosition(static_cast<UINT32>(std::min(index, text.size())), FALSE, &px, &py, &m);
    return px;
}

ID2D1Geometry* Canvas::IconGeometry(Icon icon) {
    if (!factory_) return nullptr;
    auto& g = icons_[static_cast<int>(icon)];
    if (g) return g.Get();
    std::string_view path = IconPath(icon);
    if (path.empty()) return nullptr;
    const bool filled = path.front() == 'F';
    if (filled) path.remove_prefix(1);
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory_->CreatePathGeometry(&geo))) return nullptr;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return nullptr;
    BuildIconPath(path, sink.Get(), filled);
    if (FAILED(sink->Close())) return nullptr;
    g = geo;
    return g.Get();
}

void Canvas::DrawIcon(Icon icon, const Rect& r, Color c, float stroke) {
    if (!dc_ || icon == Icon::None) return;
    ID2D1Geometry* geo = IconGeometry(icon);
    if (!geo) return;
    const float s = std::min(r.w, r.h) / 24.0f;
    const float ox = r.x + (r.w - 24.0f * s) * 0.5f, oy = r.y + (r.h - 24.0f * s) * 0.5f;
    D2D1_MATRIX_3X2_F old;
    dc_->GetTransform(&old);
    dc_->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(ox, oy) * old);
    if (!roundStroke_) {
        factory_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                                    nullptr, 0, &roundStroke_);
    }
    const bool filled = IconPath(icon).starts_with('F');
    if (auto* b = Brush(c)) {
        if (filled) dc_->FillGeometry(geo, b);
        else dc_->DrawGeometry(geo, b, stroke / s, roundStroke_.Get());  // stroke stays in DIPs under the scale
    }
    dc_->SetTransform(old);
}

void Canvas::DrawLogo(const Rect& r, Color accent, Color planet) {
    if (!dc_) return;
    const float s = std::min(r.w, r.h);
    const Point c = r.Center();
    D2D1_MATRIX_3X2_F old;
    dc_->GetTransform(&old);
    dc_->SetTransform(D2D1::Matrix3x2F::Rotation(-28.0f, D2D1::Point2F(c.x, c.y)) * old);
    if (auto* b = Brush(accent)) {
        dc_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(c.x, c.y), s * 0.44f, s * 0.18f), b, std::max(1.5f, s * 0.07f));
    }
    dc_->SetTransform(old);
    FillCircle(c, s * 0.2f, planet);
    constexpr float kRad = -28.0f * 3.14159265f / 180.0f;
    FillCircle({c.x + std::cos(kRad) * s * 0.44f, c.y + std::sin(kRad) * s * 0.44f}, std::max(1.6f, s * 0.07f), accent);
}

void Canvas::Image(ID2D1Bitmap* bmp, const Rect& dst, float radius, float opacity, bool cover) {
    if (!dc_ || !bmp || dst.w <= 0 || dst.h <= 0) return;
    const D2D1_SIZE_F bs = bmp->GetSize();
    if (bs.width <= 0 || bs.height <= 0) return;
    const float sx = dst.w / bs.width, sy = dst.h / bs.height;
    const float scale = cover ? std::max(sx, sy) : std::min(sx, sy);
    const float w = bs.width * scale, h = bs.height * scale;
    const float ox = dst.x + (dst.w - w) * 0.5f, oy = dst.y + (dst.h - h) * 0.5f;
    ComPtr<ID2D1BitmapBrush1> brush;
    const auto props = D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP,
                                                    D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
    ComPtr<ID2D1Bitmap1> bmp1;
    if (FAILED(bmp->QueryInterface(IID_PPV_ARGS(&bmp1)))) {
        // Plain ID2D1Bitmap: draw directly (no rounded clip).
        dc_->DrawBitmap(bmp, D2D1::RectF(ox, oy, ox + w, oy + h), opacity, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        return;
    }
    if (FAILED(dc_->CreateBitmapBrush(bmp1.Get(), props, D2D1::BrushProperties(opacity), &brush))) return;
    brush->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(ox, oy));
    const Rect visible = cover ? dst : Rect{ox, oy, w, h};
    const float rr = std::min({radius, visible.w * 0.5f, visible.h * 0.5f});
    dc_->FillRoundedRectangle(D2D1::RoundedRect(ToD2D(visible), rr, rr), brush.Get());
}

void Canvas::PushClip(const Rect& r) {
    if (!dc_) return;
    dc_->PushAxisAlignedClip(ToD2D(r), D2D1_ANTIALIAS_MODE_ALIASED);
    ++clipDepth_;
    clipStack_.push_back(clipStack_.empty() ? r : r.Intersect(clipStack_.back()));
}

void Canvas::PopClip() {
    if (!dc_ || clipDepth_ <= 0) return;
    dc_->PopAxisAlignedClip();
    --clipDepth_;
    if (!clipStack_.empty()) clipStack_.pop_back();
}

void Canvas::TrimCaches() {
    layouts_.clear();
    layoutLru_.clear();
}

}  // namespace orbit::ui
