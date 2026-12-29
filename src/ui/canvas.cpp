#include "canvas.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace spacesprint::ui {
using Microsoft::WRL::ComPtr;
namespace {
void check(HRESULT hr) {
    if (FAILED(hr)) throw std::runtime_error("Direct2D / DirectWrite initialization failed");
}
}

Color mix(Color a, Color b, float t) {
    t = std::clamp(t, 0.f, 1.f);
    auto part = [&](int shift) -> Color {
        const float x = static_cast<float>((a >> shift) & 255);
        const float y = static_cast<float>((b >> shift) & 255);
        return static_cast<Color>(std::round(x + (y - x) * t)) << shift;
    };
    return part(0) | part(8) | part(16);
}

Canvas::Canvas() {
    check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory_.GetAddressOf()));
    check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                              reinterpret_cast<IUnknown**>(write_.GetAddressOf())));
}

void Canvas::begin(HDC dc, RECT area, float scale) {
    if (!target_) {
        // This target presents to a GDI DC. Software rendering avoids a
        // device readback and keeps one surface for the map and the dialog.
        auto p = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        if (FAILED(factory_->CreateDCRenderTarget(&p,target_.GetAddressOf()))) {
            p.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
            check(factory_->CreateDCRenderTarget(&p,target_.ReleaseAndGetAddressOf()));
        }
        check(target_->CreateSolidColorBrush(D2D1::ColorF(0u), brush_.GetAddressOf()));
        target_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }
    // DirectWrite snaps glyphs against the DIP origin as well as the pixel
    // grid. Expand the backing surface to an origin shared by both grids.
    // The paint DC still clips the copy to the actual damaged rectangle.
    const auto dpi = std::lround(96.f * scale);
    const auto step = dpi / std::gcd(dpi, 96L);
    area.left -= area.left % step;
    area.top -= area.top % step;
    target_->SetDpi(96.f * scale, 96.f * scale);
    check(target_->BindDC(dc, &area));
    target_->BeginDraw();
    // The backing bitmap only covers the invalidated pixels. Draw in the
    // same client coordinates as a full frame, including at fractional DPI.
    target_->SetTransform(D2D1::Matrix3x2F::Translation(
        -static_cast<float>(area.left) / scale, -static_cast<float>(area.top) / scale));
    target_->Clear(D2D1::ColorF(ground));
}

void Canvas::end() {
    const auto hr = target_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) { brush_.Reset(); target_.Reset(); }
    else check(hr);
}

ID2D1SolidColorBrush* Canvas::color(Color c, float opacity) {
    brush_->SetColor(D2D1::ColorF(c, opacity));
    return brush_.Get();
}

void Canvas::fill(Box b, Color c, float radius, float opacity) {
    if (b.w <= 0 || b.h <= 0) return;
    if (radius > 0) target_->FillRoundedRectangle({b.d2d(), radius, radius}, color(c, opacity));
    else target_->FillRectangle(b.d2d(), color(c, opacity));
}

void Canvas::border(Box b, Color c, float radius, float weight) {
    if (b.w <= 0 || b.h <= 0) return;
    if (radius > 0) target_->DrawRoundedRectangle({b.d2d(), radius, radius}, color(c), weight);
    else target_->DrawRectangle(b.d2d(), color(c), weight);
}

void Canvas::circle(float x, float y, float r, Color c) {
    target_->FillEllipse({{x, y}, r, r}, color(c));
}

void Canvas::ring(float x, float y, float r, Color c, float w) {
    target_->DrawEllipse({{x, y}, r, r}, color(c), w);
}

void Canvas::line(float x, float y, float xx, float yy, Color c, float w) {
    target_->DrawLine({x, y}, {xx, yy}, color(c), w);
}

IDWriteTextFormat* Canvas::font(float size, int weight, Align align) {
    const auto key = (static_cast<int>(size * 10) * 1000 + weight) * 3 + static_cast<int>(align);
    if (auto it = fonts_.find(key); it != fonts_.end()) return it->second.Get();
    ComPtr<IDWriteTextFormat> format;
    check(write_->CreateTextFormat(L"Segoe UI", nullptr, static_cast<DWRITE_FONT_WEIGHT>(weight),
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"zh-CN", format.GetAddressOf()));
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    format->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    format->SetTextAlignment(align == Align::left ? DWRITE_TEXT_ALIGNMENT_LEADING :
        align == Align::right ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_CENTER);
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    ComPtr<IDWriteInlineObject> mark;
    check(write_->CreateEllipsisTrimmingSign(format.Get(), mark.GetAddressOf()));
    format->SetTrimming(&trim, mark.Get());
    return fonts_.emplace(key, std::move(format)).first->second.Get();
}

void Canvas::text(std::wstring_view value, Box b, float size, Color c, int weight, Align a) {
    if (value.empty() || b.w < size * .6f || b.h < 3) return;
    target_->DrawText(value.data(), static_cast<UINT32>(value.size()), font(size, weight, a),
                      b.d2d(), color(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

float Canvas::width(std::wstring_view value, float size, int weight) {
    if (value.empty()) return 0;
    ComPtr<IDWriteTextLayout> layout;
    check(write_->CreateTextLayout(value.data(), static_cast<UINT32>(value.size()),
        font(size, weight, Align::left), 32768.f, 120.f, layout.GetAddressOf()));
    DWRITE_TEXT_METRICS metrics{};
    check(layout->GetMetrics(&metrics));
    return std::ceil(metrics.widthIncludingTrailingWhitespace);
}

void Canvas::clip(Box b) { target_->PushAxisAlignedClip(b.d2d(), D2D1_ANTIALIAS_MODE_ALIASED); }
void Canvas::unclip() { target_->PopAxisAlignedClip(); }

void Canvas::icon(Icon i, float x, float y, float size, Color c, float weight) {
    const float k = size / 24;
    x -= 12 * k;
    y -= 12 * k;
    auto p = [&](float a, float b, float d, float e) {
        line(x + a * k, y + b * k, x + d * k, y + e * k, c, weight);
    };
    auto r = [&](float a, float b, float w, float h, float curve = 0) {
        border({x + a * k, y + b * k, w * k, h * k}, c, curve * k, weight);
    };
    auto dot = [&](float a, float b, float rad) { circle(x + a*k, y + b*k, rad*k, c); };
    switch (i) {
    case Icon::folder: case Icon::browse:
        p(2,5,9,5); p(9,5,12,8); p(12,8,22,8); p(22,8,22,20);
        p(22,20,2,20); p(2,20,2,5); p(2,10,22,10);
        if (i == Icon::browse) { p(9,15,15,15); p(12,12,12,18); }
        break;
    case Icon::disk:
        r(2,13,20,7,2); p(2.1f,14.5f,5,5); p(5,5,19,5); p(19,5,21.9f,14.5f);
        dot(17.8f,16.6f,1); p(5,16.5f,9,16.5f); break;
    case Icon::chevron: p(9,6,15,12); p(15,12,9,18); break;
    case Icon::down: p(6,9,12,15); p(12,15,18,9); break;
    case Icon::previous: p(4,12,20,12); p(4,12,11,5); p(4,12,11,19); break;
    case Icon::next: p(4,12,20,12); p(20,12,13,5); p(20,12,13,19); break;
    case Icon::up: p(12,4,12,20); p(12,4,5,11); p(12,4,19,11); break;
    case Icon::arrow_down: p(12,4,12,20); p(12,20,5,13); p(12,20,19,13); break;
    case Icon::refresh: {
        constexpr float pi = 3.141592654f;
        for (int a = 0; a < 2; ++a) {
            float start = a * pi + .16f;
            float xx = 12 + 8.5f * std::cos(start), yy = 12 + 8.5f * std::sin(start);
            for (int u = 1; u <= 15; ++u) {
                const float angle = start + u * (pi-.70f) / 15;
                const auto dx = 12 + 8.5f * std::cos(angle), dy = 12 + 8.5f * std::sin(angle);
                p(xx, yy, dx, dy); xx = dx; yy = dy;
            }
            const int sign = a ? -1 : 1;
            p(xx - sign * .7f, yy - sign * 5.5f, xx, yy);
            p(xx, yy, xx + sign * 5.5f, yy - sign * .5f);
        }
        break;
    }
    case Icon::stop: fill({x+5*k,y+5*k,14*k,14*k},c,2*k); break;
    case Icon::search: ring(x+10*k,y+10*k,7*k,c,weight); p(15,15,21,21); break;
    case Icon::check: p(4,12,9,17); p(9,17,20,6); break;
    case Icon::file:
        p(5,3,14,3); p(14,3,19,8); p(19,8,19,21); p(19,21,5,21); p(5,21,5,3);
        p(14,3,14,8); p(14,8,19,8); p(8,12,16,12); p(8,16,14,16); break;
    case Icon::locate: p(6,5,6,19); p(6,19,18,19); p(18,19,18,14); p(6,5,11,5);
        p(11,12,20,3); p(13,3,20,3); p(20,3,20,10); break;
    case Icon::copy: r(8,8,13,13,2); p(15,6,15,3); p(15,3,3,3); p(3,3,3,15); p(3,15,6,15); break;
    case Icon::clear: case Icon::close: p(5,5,19,19); p(5,19,19,5); break;
    case Icon::minimize: p(4,12,20,12); break;
    case Icon::maximize: r(5,5,14,14); break;
    case Icon::restore: r(4,8,12,12); p(8,6,8,4); p(8,4,20,4); p(20,4,20,16); p(20,16,18,16); break;
    case Icon::grid: r(3,3,7,18,1); r(14,3,7,9,1); r(14,16,7,5,1); break;
    case Icon::list:
        for (int j = 0; j < 3; ++j) {
            const float v = 6.f + j * 6.f;
            p(8,v,21 - j*3.f,v); dot(4,v,1.4f);
        }
        break;
    case Icon::warning: p(12,3,2,20); p(2,20,22,20); p(22,20,12,3); p(12,9,12,14); dot(12,17,1); break;
    case Icon::details: ring(x+12*k,y+12*k,9*k,c,weight); p(12,10,12,17); dot(12,7,1.2f); break;
    case Icon::menu: dot(5,12,1.6f); dot(12,12,1.6f); dot(19,12,1.6f); break;
    case Icon::crosshair: ring(x+12*k,y+12*k,7*k,c,weight); dot(12,12,2);
        p(12,2,12,6); p(12,18,12,22); p(2,12,6,12); p(18,12,22,12); break;
    case Icon::bin: case Icon::erase:
        p(2,6,22,6); p(9,6,9,3); p(9,3,15,3); p(15,3,15,6);
        p(5,6,6,21); p(6,21,18,21); p(18,21,19,6);
        if (i == Icon::erase) { p(9,11,15,17); p(9,17,15,11); }
        else { p(10,10,10,17); p(14,10,14,17); }
        break;
    }
}

} // namespace spacesprint::ui
