#pragma once

// Draws the real shells into a software bitmap: which controls exist, which texts were cut, and clicks through accessibility.
// With ORBITSTREAM_SNAPSHOT_DIR set, Save() writes a PNG for a visual check.
#include <d2d1_1.h>
#include <gtest/gtest.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <functional>

#include "core/Locale.h"
#include "platform/Win32.h"
#include "ui/Ui.h"

namespace orbit::testing {

struct Rig {
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
    Microsoft::WRL::ComPtr<IWICBitmap> bmp;
    Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> dc;
    ui::Canvas canvas;
    ui::Ui ui{canvas};
    int w, h;
    std::int64_t t = 1'000'000;
    std::string cut;
    Rig(int width, int height) : w(width), h(height) {
        (void)::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) return;
        if (FAILED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp))) return;
        Microsoft::WRL::ComPtr<ID2D1Factory1> f;
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf()))) return;
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
        if (SUCCEEDED(f->CreateWicBitmapRenderTarget(bmp.Get(), props, &rt))) (void)rt.As(&dc);
    }
    void Save(const std::wstring& name) const {
        wchar_t dir[MAX_PATH]{};
        if (!::GetEnvironmentVariableW(L"ORBITSTREAM_SNAPSHOT_DIR", dir, MAX_PATH)) return;
        Microsoft::WRL::ComPtr<IWICStream> st;
        Microsoft::WRL::ComPtr<IWICBitmapEncoder> enc;
        Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> fr;
        const std::wstring path = std::wstring(dir) + L"\\" + name + L".png";
        ASSERT_TRUE(SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path.c_str(), GENERIC_WRITE)));
        ASSERT_TRUE(SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(st.Get(), WICBitmapEncoderNoCache)));
        ASSERT_TRUE(SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr)) && SUCCEEDED(fr->WriteSource(bmp.Get(), nullptr)));
        ASSERT_TRUE(SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit()));
    }
    void Frame(const std::function<void(ui::Ui&)>& draw, std::vector<ui::InputEvent> ev = {}) {
        dc->BeginDraw();
        dc->Clear(D2D1::ColorF(0.05f, 0.06f, 0.08f, 1.0f));
        canvas.Begin(dc.Get());
        ui.BeginFrame({{static_cast<float>(w), static_cast<float>(h)}, ui::MakePalette(ui::ThemeMode::Dark, ui::Accent::Teal), t, true}, ev);
        draw(ui);
        ui.EndFrame();
        cut.clear();
        for (const auto& tt : canvas.Truncated()) cut += platform::WideToUtf8(tt.full) + " | ";
        canvas.End();
        (void)dc->EndDraw();
        t += 50'000;
    }
    [[nodiscard]] bool Has(std::wstring_view name) const {
        return std::ranges::any_of(ui.Elements(), [&](const auto& e) { return e.name.find(name) != std::wstring::npos; });
    }
    bool Activate(const std::function<void(ui::Ui&)>& draw, std::wstring_view name) {
        for (const auto& e : ui.Elements()) {
            if (e.name != name) continue;
            ui::InputEvent a;
            a.type = ui::InputEvent::Type::Activate;
            a.target = e.id;
            Frame(draw, {a});
            return true;
        }
        return false;
    }
};

struct Lang {
    Language prev = CurrentLanguage();
    ~Lang() { SetCurrentLanguage(prev); }
};

}  // namespace orbit::testing
