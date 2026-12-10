// Battery levels over HID++ 2.0 (Logitech), read straight from the receiver or cable.
// One thread sleeps on overlapped reads; it wakes only when a device speaks up.
#include "devices.h"
#include <cfgmgr32.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <string.h>
#include <wchar.h>

namespace {

constexpr int kMaxPorts = 8, kReport = 20;
constexpr BYTE kLong = 0x11, kSoftwareId = 0x0A;
constexpr DWORD kReplyTimeout = 2000, kPollIdle = 10 * 60 * 1000, kPollUnknown = 20 * 1000;
constexpr DWORD kPollBurst[] = {1500, 4000, 10000};   // extra polls after a rescan

enum Stage : BYTE { kFindType, kGetType, kFindBattery, kFindOldBattery, kFindWireless, kGetStatus, kReady, kIgnored };

// A device behind a port: index 1 is a mouse on a receiver, 0xFF is one on a cable.
struct Node {
    BYTE index;
    Stage stage;
    BYTE type, battery, wireless;   // feature indexes
    bool oldBattery, pending;
    DeviceKind kind;
    Reading reading;
    ULONGLONG stamp, tried;
};

struct Port {
    HANDLE file;
    OVERLAPPED rd, wr;
    BYTE in[kReport], out[kReport];
    wchar_t path[300];
    Node nodes[2];
    Node* busy;
    ULONGLONG deadline;
};

HWND g_target;
HANDLE g_wake;
Port* g_ports[kMaxPorts];
LPARAM g_posted[kDeviceKinds];   // -1: nothing posted yet

void publish() {
    for (int k = 0; k < kDeviceKinds; k++) {
        const Node* best = nullptr;
        for (Port* p : g_ports)
            if (p)
                for (Node& n : p->nodes)
                    if (n.kind == k && n.reading.present && (!best || n.stamp > best->stamp)) best = &n;
        LPARAM v = best ? packReading(best->reading) : 0;
        if (v != g_posted[k] && PostMessageW(g_target, WM_APP_READING, k, v)) g_posted[k] = v;
    }
}

bool startRead(Port* p) {
    HANDLE e = p->rd.hEvent;
    p->rd = {};
    p->rd.hEvent = e;
    ResetEvent(e);
    return ReadFile(p->file, p->in, kReport, nullptr, &p->rd) || GetLastError() == ERROR_IO_PENDING;
}

bool startWrite(Port* p) {
    DWORD n;
    if (p->wr.Internal == STATUS_PENDING) {
        CancelIoEx(p->file, &p->wr);
        GetOverlappedResult(p->file, &p->wr, &n, TRUE);
    }
    HANDLE e = p->wr.hEvent;
    p->wr = {};
    p->wr.hEvent = e;
    return WriteFile(p->file, p->out, kReport, nullptr, &p->wr) || GetLastError() == ERROR_IO_PENDING;
}

void closePort(Port*& p) {
    DWORD n;
    CancelIoEx(p->file, nullptr);
    if (p->rd.Internal == STATUS_PENDING) GetOverlappedResult(p->file, &p->rd, &n, TRUE);
    if (p->wr.Internal == STATUS_PENDING) GetOverlappedResult(p->file, &p->wr, &n, TRUE);
    CloseHandle(p->file);
    CloseHandle(p->rd.hEvent);
    CloseHandle(p->wr.hEvent);
    HeapFree(GetProcessHeap(), 0, p);
    p = nullptr;
}

bool isHidpp(HANDLE file) {
    PHIDP_PREPARSED_DATA data;
    HIDP_CAPS caps{};
    if (!HidD_GetPreparsedData(file, &data)) return false;
    HidP_GetCaps(data, &caps);
    HidD_FreePreparsedData(data);
    return caps.UsagePage >= 0xFF00 && (caps.Usage & 0xFF) == 2 && caps.InputReportByteLength == kReport &&
           caps.OutputReportByteLength == kReport;
}

void openPort(const wchar_t* path) {
    Port** slot = nullptr;
    for (Port*& p : g_ports) {
        if (!p) slot = slot ? slot : &p;
        else if (!_wcsicmp(p->path, path)) return;
    }
    if (!slot || wcslen(path) >= ARRAYSIZE(Port::path)) return;
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OVERLAPPED, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    Port* p = isHidpp(file) ? (Port*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Port)) : nullptr;
    if (!p) {
        CloseHandle(file);
        return;
    }
    p->file = file;
    wcscpy_s(p->path, path);
    p->rd.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    p->wr.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    p->nodes[0].index = 1;
    p->nodes[1].index = 0xFF;
    for (Node& n : p->nodes) n.kind = kDeviceKinds;
    *slot = p;
    if (!p->rd.hEvent || !p->wr.hEvent || !startRead(p)) closePort(*slot);
}

void scan() {
    GUID hid;
    HidD_GetHidGuid(&hid);
    for (int attempt = 0; attempt < 3; attempt++) {
        ULONG size = 0;
        if (CM_Get_Device_Interface_List_SizeW(&size, &hid, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS) return;
        auto list = (wchar_t*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size + 1) * sizeof(wchar_t));
        if (!list) return;
        CONFIGRET r = CM_Get_Device_Interface_ListW(&hid, nullptr, list, size, CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (r == CR_SUCCESS)
            for (wchar_t* s = list; *s; s += wcslen(s) + 1) {
                // Only Logitech interfaces are ever opened.
                wchar_t lower[300];
                if (wcslen(s) >= ARRAYSIZE(lower)) continue;
                wcscpy_s(lower, s);
                _wcslwr_s(lower);
                if (wcsstr(lower, L"vid_046d") || wcsstr(lower, L"vid&02046d") || wcsstr(lower, L"vid&0002046d")) openPort(s);
            }
        HeapFree(GetProcessHeap(), 0, list);
        if (r != CR_BUFFER_SMALL) return;
    }
}

// Request for the node's current stage: feature index, function, up to two parameters.
void request(const Node& n, BYTE (&out)[kReport]) {
    BYTE feature = 0, fn = 0;
    WORD arg = 0;
    switch (n.stage) {
    case kFindType: arg = 0x0005; break;
    case kGetType: feature = n.type; fn = 2; break;
    case kFindBattery: arg = 0x1004; break;
    case kFindOldBattery: arg = 0x1000; break;
    case kFindWireless: arg = 0x1D4B; break;
    default: feature = n.battery; fn = n.oldBattery ? 0 : 1; break;
    }
    memset(out, 0, kReport);
    out[0] = kLong;
    out[1] = n.index;
    out[2] = feature;
    out[3] = (BYTE)(fn << 4 | kSoftwareId);
    out[4] = HIBYTE(arg);
    out[5] = LOBYTE(arg);
}

// Sends the next pending request on an idle port.
void pump(Port* p) {
    if (p->busy) return;
    for (Node& n : p->nodes) {
        if (!n.pending || n.stage == kIgnored) continue;
        if (n.stage == kReady) n.stage = kGetStatus;
        request(n, p->out);
        n.tried = GetTickCount64();
        if (!startWrite(p)) {
            n.pending = false;
            continue;
        }
        p->busy = &n;
        p->deadline = n.tried + kReplyTimeout;
        return;
    }
}

void setReading(Node& n, const BYTE* d) {
    int percent = d[0];
    bool charging;
    if (n.oldBattery) {
        charging = d[2] == 1 || d[2] == 2 || d[2] == 4;
    } else {
        // Some devices report only a coarse level: full, good, low, critical.
        if (!percent && d[1]) percent = d[1] & 8 ? 100 : d[1] & 4 ? 50 : d[1] & 2 ? 20 : 5;
        charging = d[2] == 1 || d[2] == 2;
    }
    // A charging legacy device reports no level; keep the last one.
    if (!percent && n.oldBattery && charging) percent = n.reading.percent;
    if (percent > 100) return;
    n.reading = {true, charging, (BYTE)percent};
    n.stamp = GetTickCount64();
    publish();
}

void advance(Node& n, const BYTE* d) {
    switch (n.stage) {
    case kFindType:
        n.type = d[0];
        n.stage = d[0] ? kGetType : kIgnored;
        break;
    case kGetType:
        n.kind = d[0] == 3 ? kMouse : d[0] == 8 ? kHeadset : kDeviceKinds;
        n.stage = n.kind == kDeviceKinds ? kIgnored : kFindBattery;
        break;
    case kFindBattery:
        n.battery = d[0];
        n.stage = d[0] ? kFindWireless : kFindOldBattery;
        break;
    case kFindOldBattery:
        n.battery = d[0];
        n.oldBattery = true;
        n.stage = d[0] ? kFindWireless : kIgnored;
        break;
    case kFindWireless:
        n.wireless = d[0];
        n.stage = kGetStatus;
        break;
    default:   // the status itself is picked up in receive()
        n.stage = kReady;
        n.pending = false;
        break;
    }
}

void receive(Port* p) {
    const BYTE* r = p->in;
    if (r[0] != kLong) return;
    for (Node& n : p->nodes) {
        if (r[1] != n.index || n.stage == kIgnored) continue;
        BYTE fn = r[3] >> 4, sw = r[3] & 15;
        bool mine = p->busy == &n;
        if (mine && (r[2] == 0xFF || r[2] == 0x8F) && r[3] == p->out[2] && r[4] == p->out[3]) {
            n.pending = false;
            p->busy = nullptr;
            return;
        }
        // Replies to other programs' battery requests are just as good as our own.
        if (n.battery && n.stage >= kGetStatus && r[2] == n.battery && (n.oldBattery ? fn == 0 : fn == 1 || (fn == 0 && !sw)))
            setReading(n, r + 4);
        else if (n.wireless && r[2] == n.wireless && !sw)
            n.pending = true;   // the device has just reconnected
        else if (n.stage < kReady && !mine && GetTickCount64() - n.tried > 3000)
            n.pending = true;   // it is awake after all: carry on where we stopped
        if (mine && r[2] == p->out[2] && r[3] == p->out[3]) {
            p->busy = nullptr;
            advance(n, r + 4);
        }
        return;
    }
}

DWORD WINAPI run(void*) {
    size_t burst = 0;
    ULONGLONG nextPoll = 0;
    for (LPARAM& v : g_posted) v = -1;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now >= nextPoll) {
            scan();
            bool known = false, any = false;
            for (Port* p : g_ports)
                if (any |= p != nullptr; p)
                    for (Node& n : p->nodes) {
                        n.pending = n.stage != kIgnored;
                        known |= n.reading.present;
                    }
            if (!any) publish();   // nothing plugged in: take down a level remembered from last time
            nextPoll = now + (burst < ARRAYSIZE(kPollBurst) ? kPollBurst[burst++] : known ? kPollIdle : kPollUnknown);
        }

        HANDLE events[1 + kMaxPorts]{g_wake};
        Port** owner[1 + kMaxPorts]{};
        DWORD count = 1;
        ULONGLONG until = nextPoll;
        for (Port*& p : g_ports) {
            if (!p) continue;
            if (p->busy && now >= p->deadline) {   // asleep or switched off: keep the last reading
                p->busy->pending = false;
                p->busy = nullptr;
            }
            pump(p);
            if (p->busy && p->deadline < until) until = p->deadline;
            owner[count] = &p;
            events[count++] = p->rd.hEvent;
        }
        now = GetTickCount64();
        DWORD w = WaitForMultipleObjects(count, events, FALSE, until > now ? (DWORD)(until - now) : 0);
        if (w == WAIT_OBJECT_0) {
            burst = 0;
            nextPoll = 0;
        } else if (w == WAIT_FAILED) {
            Sleep(1000);
        } else if (w > WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + count) {
            Port*& p = *owner[w - WAIT_OBJECT_0];
            DWORD n = 0;
            bool ok = GetOverlappedResult(p->file, &p->rd, &n, FALSE) != 0;
            if (ok && n == kReport) receive(p);
            if (!ok || !startRead(p)) {   // unplugged
                closePort(p);
                publish();
            }
        }
    }
}

}  // namespace

void batteryStart(HWND target) {
    g_target = target;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (HANDLE t = CreateThread(nullptr, 64 * 1024, run, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)) CloseHandle(t);
}

void batteryRescan() {
    if (g_wake) SetEvent(g_wake);
}
