#pragma once
#include <windows.h>

// Every kind of device the strip knows about. Adding one means adding a row to
// kDevices; layout, spacers and tooltip already work with any number of rows.
enum DeviceKind : BYTE { kMouse, kHeadset, kDeviceKinds };

struct DeviceInfo {
    wchar_t glyph;   // Segoe Fluent Icons
    bool shown;      // false: tracked, but never drawn
};

constexpr DeviceInfo kDevices[kDeviceKinds] = {
    {0xE962, true},    // mouse
    {0xE7F6, false},   // headset: prepared, switched off until there is one
};

struct Reading {
    bool present;
    bool charging;
    BYTE percent;
};

inline LPARAM packReading(Reading r) { return r.percent | r.charging << 8 | r.present << 9; }
inline Reading unpackReading(LPARAM v) { return {(v >> 9 & 1) != 0, (v >> 8 & 1) != 0, (BYTE)v}; }

// Posted by the battery thread: wParam = DeviceKind, lParam = packed Reading.
constexpr UINT WM_APP_READING = WM_APP + 1;

// battery.cpp
void batteryStart(HWND target);
void batteryRescan();   // devices came or went, or the PC woke up
