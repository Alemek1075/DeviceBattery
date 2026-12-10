// Shows device battery levels in the Windows 11 tray, between the chevron and the language.
//
// A tray icon is always a 16 px square, too narrow for an icon plus a number. So the program
// adds a few blank tray icons purely to reserve room, and lays a child window of the taskbar
// over them. Being a child, it hides, moves and stacks together with the taskbar.
#include "devices.h"
#include "draw.h"
#include <dbt.h>
#include <shellapi.h>
#include <math.h>
#include <psapi.h>
#include <string.h>
#include <wchar.h>

namespace {

constexpr wchar_t kName[] = L"DeviceBattery";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kOwnKey[] = L"Software\\DeviceBattery";
constexpr wchar_t kTrayKey[] = L"Control Panel\\NotifyIconSettings";
constexpr int kMaxSlots = 8;
constexpr int kSidePadding = 6;                       // DIPs kept free on both sides of the strip
constexpr DWORD kTipDelay = 800, kTipFade = 170, kTipLife = 5000;
constexpr UINT kSettleSteps[] = {60, 250, 800, 2000};   // re-measure while the taskbar animates
constexpr UINT kWatchdog = 60 * 1000;

enum Timer : UINT_PTR { kTimerSettle = 1, kTimerWatchdog, kTimerTip, kTimerTrim };
enum TipState { kTipNone, kTipWaiting, kTipIn, kTipShown, kTipOut };

HINSTANCE g_inst;
HWND g_main, g_strip, g_tip, g_taskbar;
HICON g_blank;
HWINEVENTHOOK g_hook;
UINT g_taskbarCreated;
wchar_t g_path[MAX_PATH];
ULONGLONG g_started;

Reading g_readings[kDeviceKinds];
int g_slots;                 // blank tray icons currently added
int g_slotWidth;             // measured, in pixels
int g_settleStep;
RECT g_place;                // where the strip sits, in taskbar coordinates
bool g_hover, g_light;
float g_scale = 1;
Bitmap g_normal, g_hovered, g_tipBitmap;
TipState g_tipState;
ULONGLONG g_tipSince;
BYTE g_tipAlpha;

void updateAll();

// ---- registry -------------------------------------------------------------------------------

void setAutostart() {
    wchar_t want[MAX_PATH + 2], have[MAX_PATH + 2];
    swprintf_s(want, L"\"%s\"", g_path);
    DWORD size = sizeof have;
    if (!RegGetValueW(HKEY_CURRENT_USER, kRunKey, kName, RRF_RT_REG_SZ, nullptr, have, &size) && !wcscmp(want, have)) return;
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, kName, REG_SZ, want, (DWORD)((wcslen(want) + 1) * sizeof(wchar_t)));
}

// Windows tucks every new tray icon into the overflow menu. Pin ours next to the chevron, once:
// if the user later unpins them, that choice stays.
void pinSlots() {
    HKEY root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kTrayKey, 0, KEY_READ, &root)) return;
    const wchar_t* file = wcsrchr(g_path, L'\\');
    wchar_t id[64];
    for (DWORD i = 0, n = ARRAYSIZE(id); !RegEnumKeyExW(root, i, id, &n, nullptr, nullptr, nullptr, nullptr); i++, n = ARRAYSIZE(id)) {
        wchar_t path[MAX_PATH * 2];
        DWORD size = sizeof path, done, one = 1;
        if (RegGetValueW(root, id, L"ExecutablePath", RRF_RT_REG_SZ, nullptr, path, &size)) continue;
        // Paths under known folders are stored as "{guid}\rest"; matching the file name is enough there.
        const wchar_t* tail = wcsrchr(path, L'\\');
        bool ours = path[0] == L'{' ? tail && file && !_wcsicmp(tail, file) : !_wcsicmp(path, g_path);
        if (!ours) continue;
        size = sizeof done;
        if (!RegGetValueW(HKEY_CURRENT_USER, kOwnKey, id, RRF_RT_REG_DWORD, nullptr, &done, &size)) continue;
        if (!RegSetKeyValueW(root, id, L"IsPromoted", REG_DWORD, &one, sizeof one))
            RegSetKeyValueW(HKEY_CURRENT_USER, kOwnKey, id, REG_DWORD, &one, sizeof one);
    }
    RegCloseKey(root);
}

void uninstall() {
    if (HWND w = FindWindowW(kName, nullptr)) SendMessageTimeoutW(w, WM_CLOSE, 0, 0, SMTO_ABORTIFHUNG, 3000, nullptr);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, kName);
    RegDeleteTreeW(HKEY_CURRENT_USER, kOwnKey);
}

// A sleeping mouse does not answer, so after a restart the last known level fills in until it wakes.
void loadReadings() {
    for (int k = 0; k < kDeviceKinds; k++) {
        wchar_t name[16];
        swprintf_s(name, L"Level%d", k);
        DWORD v, size = sizeof v;
        if (!RegGetValueW(HKEY_CURRENT_USER, kOwnKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) && v <= 100)
            g_readings[k] = {true, false, (BYTE)v};
    }
}

void saveReading(WPARAM k) {
    wchar_t name[16];
    swprintf_s(name, L"Level%d", (int)k);
    DWORD v = g_readings[k].percent;
    RegSetKeyValueW(HKEY_CURRENT_USER, kOwnKey, name, REG_DWORD, &v, sizeof v);
}

bool taskbarIsLight() {
    DWORD v = 0, size = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &v, &size);
    return v != 0;
}

// ---- what to show ---------------------------------------------------------------------------

int visibleItems(StripItem (&items)[kDeviceKinds]) {
    int n = 0;
    for (int k = 0; k < kDeviceKinds; k++)
        if (kDevices[k].shown && g_readings[k].present) items[n++] = {kDevices[k].glyph, g_readings[k].percent};
    return n;
}

void tipText(wchar_t (&out)[128]) {
    out[0] = 0;
    for (int k = 0; k < kDeviceKinds; k++) {
        const Reading& r = g_readings[k];
        if (!kDevices[k].shown || !r.present) continue;
        size_t len = wcslen(out);
        swprintf_s(out + len, ARRAYSIZE(out) - len, L"%s%s %u%%", len ? L"\n" : L"",
                   r.charging ? L"Charging" : L"Charged", (unsigned)r.percent);
    }
}

// ---- tooltip --------------------------------------------------------------------------------

void presentTip() {
    POINT src{};
    SIZE size{g_tipBitmap.w, g_tipBitmap.h};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, g_tipAlpha, AC_SRC_ALPHA};
    UpdateLayeredWindow(g_tip, nullptr, nullptr, &size, g_tipBitmap.dc, &src, 0, &blend, ULW_ALPHA);
}

void closeTip() {
    KillTimer(g_main, kTimerTip);
    if (g_tip) DestroyWindow(g_tip);
    g_tip = nullptr;
    g_tipState = kTipNone;
    g_tipBitmap.destroy();
    SetTimer(g_main, kTimerTrim, 3000, nullptr);
}

void openTip() {
    wchar_t text[128];
    tipText(text);
    RECT bar;
    POINT cursor;
    if (!text[0] || !GetWindowRect(g_taskbar, &bar) || !GetCursorPos(&cursor) || !drawTip(g_tipBitmap, text, g_scale, g_light)) {
        closeTip();
        return;
    }
    int margin = lroundf(kTipMargin * g_scale);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(g_taskbar, MONITOR_DEFAULTTOPRIMARY), &mi);
    int x = cursor.x - g_tipBitmap.w / 2;
    int right = mi.rcMonitor.right - g_tipBitmap.w + margin, left = mi.rcMonitor.left - margin;
    x = x > right ? right : x < left ? left : x;
    int y = bar.top - margin - (g_tipBitmap.h - margin);   // 12 DIPs above the taskbar
    if (g_tip) DestroyWindow(g_tip);
    g_tip = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST, kName, nullptr,
                            WS_POPUP, x, y, g_tipBitmap.w, g_tipBitmap.h, nullptr, nullptr, g_inst, nullptr);
    if (!g_tip) {
        closeTip();
        return;
    }
    g_tipAlpha = 0;
    presentTip();
    SetWindowPos(g_tip, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    g_tipState = kTipIn;
    g_tipSince = GetTickCount64();
    SetTimer(g_main, kTimerTip, 10, nullptr);
}

void hideTip() {
    if (g_tipState == kTipWaiting) closeTip();
    if (g_tipState != kTipIn && g_tipState != kTipShown) return;
    g_tipState = kTipOut;
    g_tipSince = GetTickCount64() - (255 - g_tipAlpha) * kTipFade / 255;
    SetTimer(g_main, kTimerTip, 10, nullptr);
}

void onTipTimer() {
    ULONGLONG t = GetTickCount64() - g_tipSince;
    switch (g_tipState) {
    case kTipWaiting: openTip(); break;
    case kTipIn:
        g_tipAlpha = t >= kTipFade ? 255 : (BYTE)(t * 255 / kTipFade);
        presentTip();
        if (g_tipAlpha == 255) {
            g_tipState = kTipShown;
            SetTimer(g_main, kTimerTip, kTipLife, nullptr);
        }
        break;
    case kTipShown: hideTip(); break;
    case kTipOut:
        if (t >= kTipFade) {
            closeTip();
            break;
        }
        g_tipAlpha = (BYTE)(255 - t * 255 / kTipFade);
        presentTip();
        break;
    default: KillTimer(g_main, kTimerTip);
    }
}

// ---- the strip ------------------------------------------------------------------------------

void presentStrip() {
    Bitmap& b = g_hover ? g_hovered : g_normal;
    if (!IsWindow(g_strip) || !b.dc) return;
    POINT src{};
    SIZE size{b.w, b.h};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(g_strip, nullptr, nullptr, &size, b.dc, &src, 0, &blend, ULW_ALPHA);
}

void renderStrip() {
    StripItem items[kDeviceKinds];
    int n = visibleItems(items), w = g_place.right - g_place.left, h = g_place.bottom - g_place.top;
    if (!n || w <= 0 || h <= 0) return;
    if (g_normal.create(w, h) && g_hovered.create(w, h) && drawStrip(g_normal, items, n, g_scale, g_light, false) &&
        drawStrip(g_hovered, items, n, g_scale, g_light, true))
        presentStrip();
    SetTimer(g_main, kTimerTrim, 3000, nullptr);
}

void leaveStrip() {
    if (!g_hover) return;
    g_hover = false;
    presentStrip();
    hideTip();
}

void hideStrip() {
    leaveStrip();
    if (IsWindow(g_strip)) ShowWindow(g_strip, SW_HIDE);
}

// ---- blank tray icons -----------------------------------------------------------------------

NOTIFYICONDATAW slotData(int i) {
    NOTIFYICONDATAW d{sizeof d};
    d.hWnd = g_main;
    d.uID = i + 1;
    return d;
}

void dropSlots(int keep) {
    while (g_slots > keep) {
        auto d = slotData(--g_slots);
        Shell_NotifyIconW(NIM_DELETE, &d);
    }
}

// Returns false while the taskbar is not accepting icons yet.
bool wantSlots(int want) {
    dropSlots(want);
    while (g_slots < want) {
        auto d = slotData(g_slots);
        d.uFlags = NIF_ICON | NIF_TIP;
        d.hIcon = g_blank;
        tipText(d.szTip);
        if (!Shell_NotifyIconW(NIM_ADD, &d)) return false;
        g_slots++;
    }
    return true;
}

void retipSlots() {
    for (int i = 0; i < g_slots; i++) {
        auto d = slotData(i);
        d.uFlags = NIF_TIP;
        tipText(d.szTip);
        Shell_NotifyIconW(NIM_MODIFY, &d);
    }
}

int slotsNeeded() {
    StripItem items[kDeviceKinds];
    int n = visibleItems(items);
    if (!n) return 0;
    int slot = g_slotWidth ? g_slotWidth : lroundf(32 * g_scale);
    int need = (stripWidth(items, n, g_scale) + 2 * lroundf(kSidePadding * g_scale) + slot - 1) / slot;
    return need < 1 ? 1 : need > kMaxSlots ? kMaxSlots : need;
}

// The area the blank icons occupy; false while they are hidden in the overflow menu.
bool measureSlots(RECT& area) {
    if (!g_slots) return false;
    int sum = 0;
    RECT bar, all{};
    if (!GetWindowRect(g_taskbar, &bar)) return false;
    for (int i = 0; i < g_slots; i++) {
        NOTIFYICONIDENTIFIER id{sizeof id};
        id.hWnd = g_main;
        id.uID = i + 1;
        RECT r;
        if (FAILED(Shell_NotifyIconGetRect(&id, &r)) || r.right <= r.left) return false;
        int cy = (r.top + r.bottom) / 2;
        if (cy < bar.top || cy >= bar.bottom) return false;
        if (!i) g_slotWidth = r.right - r.left;
        sum += r.right - r.left;
        UnionRect(&all, &all, &r);
    }
    int spread = all.right - all.left - sum;
    if (spread < -2 || spread > 2) return false;
    area = {all.left - bar.left, 0, all.right - bar.left, bar.bottom - bar.top};
    return true;
}

void placeStrip() {
    RECT r;
    if (!IsWindow(g_taskbar) || !measureSlots(r)) {
        hideStrip();
        return;
    }
    int need = slotsNeeded();
    if (need != g_slots) {
        wantSlots(need);
        if (!measureSlots(r)) {
            hideStrip();
            return;
        }
    }
    if (!IsWindow(g_strip)) {
        g_strip = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_NOPARENTNOTIFY, kName, nullptr,
                                  WS_CHILD | WS_CLIPSIBLINGS, r.left, r.top, r.right - r.left, r.bottom - r.top, g_taskbar, nullptr,
                                  g_inst, nullptr);
        if (!g_strip) return;
        SetRectEmpty(&g_place);
    }
    bool resized = r.right - r.left != g_place.right - g_place.left || r.bottom - r.top != g_place.bottom - g_place.top;
    bool onTop = !GetWindow(g_strip, GW_HWNDPREV), visible = IsWindowVisible(g_strip) != 0;
    bool moved = !EqualRect(&r, &g_place);
    g_place = r;
    if (resized) renderStrip();
    if (moved || !onTop || !visible)
        SetWindowPos(g_strip, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// The taskbar has no "layout finished" event, so look again a few times after a change.
void settle() {
    g_settleStep = 0;
    placeStrip();
    SetTimer(g_main, kTimerSettle, kSettleSteps[0], nullptr);
}

void CALLBACK onTaskbarMoved(HWINEVENTHOOK, DWORD, HWND w, LONG object, LONG, DWORD, DWORD) {
    if (object != OBJID_WINDOW || !w) return;
    if (w == g_taskbar || w == FindWindowExW(g_taskbar, nullptr, L"TrayNotifyWnd", nullptr)) settle();
}

bool attachTaskbar() {
    HWND bar = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!bar) return false;
    g_taskbar = bar;
    g_scale = GetDpiForWindow(bar) / 96.f;
    g_light = taskbarIsLight();
    if (!g_hook) {
        DWORD pid, tid = GetWindowThreadProcessId(bar, &pid);
        g_hook = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE, nullptr, onTaskbarMoved, pid, tid,
                                 WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    return true;
}

// Brings the tray in line with the current readings, theme and scale.
void updateAll() {
    if (!attachTaskbar() || !wantSlots(slotsNeeded())) {
        g_settleStep = 0;
        SetTimer(g_main, kTimerSettle, 1000, nullptr);   // explorer is still starting
        return;
    }
    retipSlots();
    renderStrip();
    settle();
}

void onTaskbarRestarted() {
    if (g_hook) UnhookWinEvent(g_hook);
    g_hook = nullptr;
    if (IsWindow(g_strip)) DestroyWindow(g_strip);
    g_strip = nullptr;
    g_hover = false;
    if (g_tipState != kTipNone) closeTip();
    dropSlots(0);
    g_slotWidth = 0;
    SetRectEmpty(&g_place);
    updateAll();
}

// ---- windows --------------------------------------------------------------------------------

LRESULT stripProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_MOUSEMOVE:
        if (!g_hover) {
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, w};
            if (!TrackMouseEvent(&t)) break;
            g_hover = true;
            presentStrip();
            if (g_tipState == kTipNone || g_tipState == kTipOut) {
                if (g_tipState == kTipOut) closeTip();
                g_tipState = kTipWaiting;
                SetTimer(g_main, kTimerTip, kTipDelay, nullptr);
            }
        }
        return 0;
    case WM_MOUSELEAVE: leaveStrip(); return 0;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN: hideTip(); return 0;
    // Nothing to click here, and unhandled clicks would bubble up to the taskbar.
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    case WM_CONTEXTMENU: return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

LRESULT mainProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == g_taskbarCreated && m) {
        onTaskbarRestarted();
        return 0;
    }
    switch (m) {
    case WM_APP_READING:
        if (wp < kDeviceKinds) {
            g_readings[wp] = unpackReading(lp);
            if (g_readings[wp].present) saveReading(wp);
            updateAll();
        }
        return 0;
    case WM_TIMER:
        switch (wp) {
        case kTimerSettle:
            KillTimer(w, kTimerSettle);
            if (g_slots != slotsNeeded()) {
                updateAll();
                return 0;
            }
            pinSlots();
            placeStrip();
            if (++g_settleStep < (int)ARRAYSIZE(kSettleSteps)) SetTimer(w, kTimerSettle, kSettleSteps[g_settleStep], nullptr);
            return 0;
        case kTimerWatchdog:   // an icon dragged within the tray moves nothing else, so check now and then
            if (!IsWindow(g_taskbar)) onTaskbarRestarted();
            else placeStrip();
            return 0;
        case kTimerTip: onTipTimer(); return 0;
        case kTimerTrim:
            KillTimer(w, kTimerTrim);
            EmptyWorkingSet(GetCurrentProcess());
            return 0;
        }
        return 0;
    case WM_DEVICECHANGE:
        if (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) batteryRescan();
        return TRUE;
    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC) {
            batteryRescan();
            settle();
        }
        return TRUE;
    case WM_SETTINGCHANGE:
        if (lp && !wcscmp((const wchar_t*)lp, L"ImmersiveColorSet")) {
            if (g_light != taskbarIsLight()) updateAll();
        } else {
            settle();
        }
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED: updateAll(); return 0;
    case WM_CLOSE: DestroyWindow(w); return 0;
    case WM_ENDSESSION:
        if (wp) dropSlots(0);
        return 0;
    case WM_DESTROY:
        dropSlots(0);
        if (IsWindow(g_strip)) DestroyWindow(g_strip);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

LRESULT CALLBACK wndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    // Before CreateWindowEx returns, the handles are not stored yet: defaults are right for all three windows.
    if (w == g_main) return mainProc(w, m, wp, lp);
    if (w == g_strip) return stripProc(w, m, wp, lp);
    return DefWindowProcW(w, m, wp, lp);
}

HICON blankIcon() {
    BYTE mask[32], color[32]{};
    memset(mask, 0xFF, sizeof mask);
    return CreateIcon(g_inst, 16, 16, 1, 1, mask, color);
}

// Should anything ever go wrong, come straight back (unless it goes wrong at once).
LONG WINAPI onCrash(EXCEPTION_POINTERS*) {
    if (GetTickCount64() - g_started > 10000) {
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi;
        wchar_t cmd[MAX_PATH + 16];
        swprintf_s(cmd, L"\"%s\" /restart", g_path);
        CreateProcessW(g_path, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    }
    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR args, int) {
    g_inst = inst;
    g_started = GetTickCount64();
    DWORD len = GetModuleFileNameW(nullptr, g_path, ARRAYSIZE(g_path));
    if (!len || len >= ARRAYSIZE(g_path)) return 1;

    if (wcsstr(args, L"/uninstall")) {
        uninstall();
        return 0;
    }
    HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DeviceBattery");
    DWORD wait = WaitForSingleObject(mutex, wcsstr(args, L"/restart") ? 5000 : 0);
    if (mutex && wait == WAIT_TIMEOUT) return 0;   // already running

    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    SetUnhandledExceptionFilter(onCrash);
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    if (!drawInit()) return 1;

    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kName;
    RegisterClassW(&wc);
    g_blank = blankIcon();
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // A hidden top-level window, not a message-only one: those miss broadcasts.
    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, kName, kName, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    if (!g_main) return 1;

    DEV_BROADCAST_DEVICEINTERFACE_W filter{sizeof filter, DBT_DEVTYP_DEVICEINTERFACE};
    filter.dbcc_classguid = {0x4D1E55B2, 0xF16F, 0x11CF, {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};   // HID
    RegisterDeviceNotificationW(g_main, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);

    setAutostart();
    SetCoalescableTimer(g_main, kTimerWatchdog, kWatchdog, nullptr, 30 * 1000);
    loadReadings();
    updateAll();
    batteryStart(g_main);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    return 0;
}
