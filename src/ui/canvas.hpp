#pragma once

#include <Windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <cstdint>
#include <initializer_list>
#include <map>
#include <string_view>

namespace spacesprint::ui {

using Color = std::uint32_t;
inline constexpr Color navy = 0x112c39, ink = 0x152f3c, muted = 0x617682;
inline constexpr Color teal = 0x087a68, mint = 0x62e1ba, stroke = 0xdbe4e7;
inline constexpr Color paper = 0xffffff, ground = 0xf2f6f7;

struct Box {
    float x{}, y{}, w{}, h{};
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float cx() const { return x + w * .5f; }
    float cy() const { return y + h * .5f; }
    Box inset(float n) const { return {x + n, y + n, w - 2 * n, h - 2 * n}; }
    bool contains(float px, float py) const {
        return px >= x && py >= y && px < right() && py < bottom();
    }
    D2D1_RECT_F d2d() const { return {x, y, right(), bottom()}; }
};

enum class Align { left, center, right };
enum class Icon { folder, browse, disk, chevron, down, previous, next, up, refresh, stop,
                  search, check, file, locate, clear, copy, minimize, maximize, restore,
                  close, grid, list, arrow_down, warning, details, menu, crosshair, bin, erase };

Color mix(Color a, Color b, float t);

class Canvas {
public:
    Canvas();
    void begin(HDC dc, RECT area, float scale);
    void end();
    void fill(Box b, Color color, float radius = 0, float opacity = 1);
    void border(Box b, Color color, float radius = 0, float weight = 1);
    void circle(float x, float y, float radius, Color color);
    void ring(float x, float y, float radius, Color color, float weight = 1.5f);
    void line(float x, float y, float xx, float yy, Color color, float weight = 1);
    void text(std::wstring_view value, Box b, float size, Color color, int weight = 400,
              Align align = Align::left);
    float width(std::wstring_view value, float size, int weight = 400);
    void icon(Icon icon, float cx, float cy, float size, Color color, float weight = 1.7f);
    void clip(Box b);
    void unclip();
private:
    Microsoft::WRL::ComPtr<ID2D1Factory> factory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> write_;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> target_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    std::map<int, Microsoft::WRL::ComPtr<IDWriteTextFormat>> fonts_;
    IDWriteTextFormat* font(float size, int weight, Align align);
    ID2D1SolidColorBrush* color(Color c, float opacity = 1);
};

} // namespace spacesprint::ui
