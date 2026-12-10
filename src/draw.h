#pragma once
#include <windows.h>

struct StripItem {
    wchar_t glyph;
    BYTE percent;
};

struct Bitmap {
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    UINT32* px = nullptr;
    int w = 0, h = 0;

    bool create(int width, int height);
    void destroy();
};

bool drawInit();
int stripWidth(const StripItem* items, int count, float scale);
bool drawStrip(Bitmap& b, const StripItem* items, int count, float scale, bool light, bool hover);

constexpr int kTipMargin = 12;   // transparent room around the tooltip for its shadow, in DIPs
bool drawTip(Bitmap& b, const wchar_t* text, float scale, bool light);
