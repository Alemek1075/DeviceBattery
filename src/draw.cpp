#include "draw.h"
#include <d2d1.h>
#include <dwrite.h>
#include <math.h>
#include <wchar.h>

namespace {

constexpr float kFontSize = 12, kIconSize = 16;
constexpr float kIconGap = 4;      // icon to its number
constexpr float kItemGap = 12;     // device to device

ID2D1Factory* g_d2d;
IDWriteFactory* g_dw;

template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T* operator->() const { return p; }
    T** operator&() { return &p; }
    explicit operator bool() const { return p != nullptr; }
};

bool hasFont(const wchar_t* name) {
    Com<IDWriteFontCollection> fonts;
    UINT32 i;
    BOOL found = FALSE;
    return SUCCEEDED(g_dw->GetSystemFontCollection(&fonts)) && SUCCEEDED(fonts->FindFamilyName(name, &i, &found)) && found;
}

bool makeLayout(const wchar_t* text, float size, bool icon, IDWriteTextLayout** out) {
    const wchar_t* family = !icon ? L"Segoe UI" : hasFont(L"Segoe Fluent Icons") ? L"Segoe Fluent Icons" : L"Segoe MDL2 Assets";
    Com<IDWriteTextFormat> format;
    if (FAILED(g_dw->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, size, L"", &format)))
        return false;
    format->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return SUCCEEDED(g_dw->CreateTextLayout(text, (UINT32)wcslen(text), format.p, 4096, 4096, out));
}

struct Layout : Com<IDWriteTextLayout> {
    float w = 0, h = 0;
    Layout(const wchar_t* text, float size, bool icon) {
        DWRITE_TEXT_METRICS m;
        if (makeLayout(text, size, icon, &p) && SUCCEEDED(p->GetMetrics(&m))) {
            w = m.widthIncludingTrailingWhitespace;
            h = m.height;
        }
    }
};

struct Target {
    Com<ID2D1DCRenderTarget> rt;
    Com<ID2D1SolidColorBrush> brush;
    bool open(Bitmap& b) {
        auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
                                                  D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        RECT r{0, 0, b.w, b.h};
        if (FAILED(g_d2d->CreateDCRenderTarget(&props, &rt)) || FAILED(rt->BindDC(b.dc, &r)) ||
            FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0), &brush)))
            return false;
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0.f));
        return true;
    }
    ID2D1Brush* color(UINT32 rgb, float a) {
        brush->SetColor(D2D1::ColorF(rgb, a));
        return brush.p;
    }
    bool close() { return SUCCEEDED(rt->EndDraw()); }
};

void percentText(wchar_t (&out)[8], BYTE percent) { swprintf_s(out, L"%u%%", (unsigned)percent); }

}  // namespace

bool Bitmap::create(int width, int height) {
    if (dc && w == width && h == height) return true;
    destroy();
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof bi.bmiHeader, width, -height, 1, 32, BI_RGB};
    dc = CreateCompatibleDC(nullptr);
    bmp = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&px, nullptr, 0) : nullptr;
    if (!bmp) {
        destroy();
        return false;
    }
    old = SelectObject(dc, bmp);
    w = width;
    h = height;
    return true;
}

void Bitmap::destroy() {
    if (old) SelectObject(dc, old);
    if (bmp) DeleteObject(bmp);
    if (dc) DeleteDC(dc);
    *this = Bitmap{};
}

bool drawInit() {
    return SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d)) &&
           SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&g_dw));
}

int stripWidth(const StripItem* items, int count, float s) {
    float w = 0;
    for (int i = 0; i < count; i++) {
        wchar_t text[8];
        percentText(text, items[i].percent);
        w += (i ? kItemGap * s : 0) + roundf(kIconSize * s) + kIconGap * s + Layout(text, kFontSize * s, false).w;
    }
    return (int)ceilf(w);
}

bool drawStrip(Bitmap& b, const StripItem* items, int count, float s, bool light, bool hover) {
    Target t;
    if (!t.open(b)) return false;
    if (hover) {
        // Taskbar button highlight: 4 px in from the edges, 4 px corners, a lit top edge.
        float m = roundf(4 * s), r = 4 * s, line = roundf(s);
        D2D1_ROUNDED_RECT box{{0, m, (float)b.w, b.h - m}, r, r};
        t.rt->FillRoundedRectangle(box, t.color(0xFFFFFF, light ? 0.5f : 0.0588f));
        t.rt->PushAxisAlignedClip({0, m, (float)b.w, m + line}, D2D1_ANTIALIAS_MODE_ALIASED);
        t.rt->FillRoundedRectangle(box, t.color(0xFFFFFF, light ? 0.3f : 0.045f));
        t.rt->PopAxisAlignedClip();
    }
    UINT32 ink = light ? 0x000000 : 0xFFFFFF;
    float alpha = light ? 0.894f : 1.f;
    float x = floorf((b.w - stripWidth(items, count, s)) / 2.f), icon = roundf(kIconSize * s);
    for (int i = 0; i < count; i++) {
        wchar_t glyph[2]{items[i].glyph, 0}, text[8];
        percentText(text, items[i].percent);
        Layout g(glyph, icon, true), n(text, kFontSize * s, false);
        if (!g || !n) continue;
        t.rt->DrawTextLayout({x, roundf((b.h - g.h) / 2)}, g.p, t.color(ink, alpha));
        x += icon + kIconGap * s;
        // The taskbar sets its own labels one DIP above the centre.
        t.rt->DrawTextLayout({x, roundf((b.h - n.h) / 2 - s)}, n.p, t.color(ink, alpha));
        x += n.w + kItemGap * s;
    }
    if (!t.close()) return false;
    // A fully transparent pixel lets the mouse through, so keep every one barely there.
    for (int i = 0; i < b.w * b.h; i++)
        if (!(b.px[i] >> 24)) b.px[i] = 0x01000000;
    return true;
}

bool drawTip(Bitmap& b, const wchar_t* text, float s, bool light) {
    Layout l(text, kFontSize * s, false);
    if (!l) return false;
    float margin = roundf(kTipMargin * s);
    float line = roundf(s);
    float bw = ceilf(l.w) + 2 * roundf(9 * s) + 2 * line, bh = roundf(l.h) + 2 * roundf(8 * s);
    if (!b.create((int)(bw + 2 * margin), (int)(bh + 2 * margin))) return false;
    Target t;
    if (!t.open(b)) return false;
    D2D1_ROUNDED_RECT edge{{margin, margin, margin + bw, margin + bh}, 5 * s, 5 * s};
    D2D1_ROUNDED_RECT fill{{margin + line, margin + line, margin + bw - line, margin + bh - line}, 4 * s, 4 * s};
    t.rt->FillRoundedRectangle(fill, t.color(light ? 0xF9F9F9 : 0x2C2C2C, 1));
    t.rt->DrawTextLayout({margin + line + roundf(9 * s), margin + line + roundf(6 * s)}, l.p,
                         t.color(light ? 0x000000 : 0xFFFFFF, light ? 0.894f : 1.f));
    if (!t.close()) return false;

    // Shadow and the 20% hairline go underneath; acrylic grain goes on top.
    float cx = margin + bw / 2, cy = margin + bh / 2, r = edge.radiusX, sigma = 2.2f * s;
    auto sdf = [&](float x, float y) {
        float dx = fabsf(x - cx) - bw / 2 + r, dy = fabsf(y - cy) - bh / 2 + r;
        float ox = dx > 0 ? dx : 0, oy = dy > 0 ? dy : 0, in = dx > dy ? dx : dy;
        return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
    };
    UINT32 seed = 2463534242u;
    for (int y = 0; y < b.h; y++)
        for (int x = 0; x < b.w; x++) {
            UINT32& p = b.px[y * b.w + x];
            UINT32 a = p >> 24;
            seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
            if (a == 255) {
                UINT32 base = p & 0xFF;
                if (base < 0xF0 && base > 2 && (seed & 7) < 4) {
                    int d = (seed & 8) ? 1 : -1;
                    p = 0xFF000000 | ((p >> 16 & 255) + d) << 16 | ((p >> 8 & 255) + d) << 8 | ((p & 255) + d);
                }
                continue;
            }
            float fx = x + .5f, fy = y + .5f;
            float sh = (light ? .13f : .22f) * .5f * erfcf(sdf(fx, fy - 4 * s) / (sigma * 1.41421f));
            float cov = .5f - sdf(fx, fy);
            float hair = (light ? .06f : .2f) * (cov < 0 ? 0 : cov > 1 ? 1 : cov);
            float under = sh + hair - sh * hair;
            p = (p & 0xFFFFFF) | (UINT32)lroundf(a + (255 - a) * under) << 24;
        }
    return true;
}
