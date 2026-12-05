// MarstekTray - Windows tray monitor for Marstek Venus power stations.
//
// Talks to the device through the Marstek Device Local API (Rev 3.1.2):
// JSON-RPC over UDP on the LAN, default port 30000. The API has to be
// enabled once in the Marstek app. Polls every 60 s by default: the
// ha-marstek-local-api project reports devices becoming unstable when
// polled faster.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "json.h"

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

// ---------------------------------------------------------------- constants
static const wchar_t* kAppName = L"Marstek Tray";
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunValue = L"MarstekTray";

enum : UINT {
    WM_APP_TRAY = WM_APP + 1,
    WM_APP_DATA,
    WM_APP_DISCOVERED,
};

enum : UINT {
    ID_SHOW = 100,
    ID_REFRESH,
    ID_DISCOVER,
    ID_SET_IP,
    ID_FLIP,
    ID_AUTOSTART,
    ID_EXIT,
    ID_INTERVAL_BASE = 200,   // + seconds index
    ID_DEVICE_BASE = 300,     // + index into found list
};

static const int kIntervals[] = {30, 60, 120, 300};

// ---------------------------------------------------------------- data
struct Settings {
    std::string ip;       // device IPv4, empty = not configured
    int port = 30000;
    int intervalSec = 60;
    bool flipSigns = false;
};

struct Snapshot {
    bool online = false;
    bool everOnline = false;
    std::string error;

    std::string device;   // e.g. "VenusE"
    int fw = 0;
    std::string ip;

    bool hasSoc = false;     double soc = 0;
    bool hasOngrid = false;  double ongrid = 0;   // W, + = taken from the grid (after flip setting)
    bool hasOffgrid = false; double offgrid = 0;  // W, backup / off-grid socket
    bool hasBatP = false;    double batP = 0;     // W, + = charging (after flip setting)
    bool hasPv = false;      double pv = 0;
    bool hasTemp = false;    double temp = 0;
    bool hasRated = false;   double ratedWh = 0;
    bool hasCt = false;      double ctTotal = 0;
    std::string mode;

    SYSTEMTIME updated{};
};

struct Found {
    std::string ip, device, mac;
    int fw = 0;
};

static std::mutex g_mx;
static Settings g_set;
static Snapshot g_snap;
static std::vector<Found> g_found;
static bool g_discovering = false;

static HANDLE g_wakeEvt = nullptr;   // auto-reset: poll now
static HANDLE g_quitEvt = nullptr;   // manual-reset: shut down
static std::atomic<bool> g_discoverReq{false};

static HWND g_main = nullptr, g_popup = nullptr, g_ipDlg = nullptr;
static HINSTANCE g_inst = nullptr;
static UINT g_taskbarCreated = 0;
static HICON g_icon = nullptr;
static std::wstring g_iniPath;
static double g_dpi = 1.0;

// ---------------------------------------------------------------- helpers
static std::wstring u2w(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), &w[0], n);
    return w;
}
static std::string w2u(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}
static int S(int px) { return int(std::lround(px * g_dpi)); }

static std::wstring fmtW(double w) {
    wchar_t b[64];
    double a = std::fabs(w);
    if (a >= 1000) swprintf(b, 64, L"%.2f kW", a / 1000.0);
    else swprintf(b, 64, L"%.0f W", a);
    return b;
}

static Settings settingsCopy() { std::lock_guard<std::mutex> l(g_mx); return g_set; }
static Snapshot snapCopy() { std::lock_guard<std::mutex> l(g_mx); return g_snap; }

// Waits on the quit event; returns true when the app is shutting down.
static bool sleepOrQuit(DWORD ms) { return WaitForSingleObject(g_quitEvt, ms) == WAIT_OBJECT_0; }

// ---------------------------------------------------------------- settings file
static void loadSettings() {
    wchar_t path[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, path))) {
        std::wstring dir = std::wstring(path) + L"\\MarstekTray";
        CreateDirectoryW(dir.c_str(), nullptr);
        g_iniPath = dir + L"\\settings.ini";
    }
    wchar_t buf[128];
    GetPrivateProfileStringW(L"device", L"ip", L"", buf, 128, g_iniPath.c_str());
    g_set.ip = w2u(buf);
    g_set.port = GetPrivateProfileIntW(L"device", L"port", 30000, g_iniPath.c_str());
    g_set.intervalSec = GetPrivateProfileIntW(L"app", L"interval", 60, g_iniPath.c_str());
    g_set.flipSigns = GetPrivateProfileIntW(L"app", L"flip_signs", 0, g_iniPath.c_str()) != 0;
    if (g_set.port <= 0 || g_set.port > 65535) g_set.port = 30000;
    if (g_set.intervalSec < 10) g_set.intervalSec = 60;
}
static void saveSettings() {
    Settings s = settingsCopy();
    auto put = [&](const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
        WritePrivateProfileStringW(sec, key, v.c_str(), g_iniPath.c_str());
    };
    put(L"device", L"ip", u2w(s.ip));
    put(L"device", L"port", std::to_wstring(s.port));
    put(L"app", L"interval", std::to_wstring(s.intervalSec));
    put(L"app", L"flip_signs", s.flipSigns ? L"1" : L"0");
}

static bool autostartEnabled() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
    bool on = RegQueryValueExW(k, kRunValue, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
    RegCloseKey(k);
    return on;
}
static void setAutostart(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring v = L"\"" + std::wstring(exe) + L"\"";
        RegSetValueExW(k, kRunValue, 0, REG_SZ, (const BYTE*)v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, kRunValue);
    }
    RegCloseKey(k);
}

// ---------------------------------------------------------------- UDP
class Udp {
public:
    ~Udp() { close(); }
    // Binds the same local port as the device port when free (what the HA
    // integration does), otherwise any port.
    bool open(int port) {
        if (s_ != INVALID_SOCKET && port_ == port) return true;
        close();
        s_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_ == INVALID_SOCKET) return false;
        BOOL on = TRUE;
        setsockopt(s_, SOL_SOCKET, SO_BROADCAST, (const char*)&on, sizeof on);
        BOOL off = FALSE;
        DWORD ret = 0;
        WSAIoctl(s_, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = INADDR_ANY;
        a.sin_port = htons(u_short(port));
        if (bind(s_, (sockaddr*)&a, sizeof a) != 0) {
            a.sin_port = 0;
            if (bind(s_, (sockaddr*)&a, sizeof a) != 0) { close(); return false; }
        }
        port_ = port;
        return true;
    }
    void close() {
        if (s_ != INVALID_SOCKET) closesocket(s_);
        s_ = INVALID_SOCKET;
        port_ = -1;
    }
    bool send(const sockaddr_in& to, const std::string& msg) {
        return sendto(s_, msg.data(), int(msg.size()), 0, (const sockaddr*)&to, sizeof to) != SOCKET_ERROR;
    }
    bool recv(std::string& out, sockaddr_in& from, int timeoutMs) {
        if (timeoutMs <= 0) return false;
        fd_set fs;
        FD_ZERO(&fs);
        FD_SET(s_, &fs);
        timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
        if (select(0, &fs, nullptr, nullptr, &tv) <= 0) return false;
        char buf[8192];
        int fl = sizeof from;
        int n = recvfrom(s_, buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0) return false;
        out.assign(buf, n);
        return true;
    }

private:
    SOCKET s_ = INVALID_SOCKET;
    int port_ = -1;
};

static int g_nextId = 0;

static int idOf(const Json& j) {
    const Json* v = j.get("id");
    if (!v) return -1;
    if (v->t == Json::Num) return int(v->n);
    if (v->t == Json::Str) return atoi(v->s.c_str());
    return -1;
}

// One JSON-RPC call. Unique ids per request (required by Venus E fw 139+,
// per the HA integration). Replies from other addresses or with other ids
// are dropped.
static bool rpc(Udp& u, const sockaddr_in& dst, const char* method, const char* params,
                Json& result, std::string& err, int timeoutMs = 4000, int attempts = 2) {
    for (int at = 0; at < attempts; ++at) {
        g_nextId = g_nextId % 999999 + 1;
        int id = g_nextId;
        char req[512];
        snprintf(req, sizeof req, "{\"id\":%d,\"method\":\"%s\",\"params\":%s}", id, method, params);
        if (!u.send(dst, req)) { err = std::string(method) + ": send failed"; return false; }
        DWORD start = GetTickCount();
        for (;;) {
            int left = timeoutMs - int(GetTickCount() - start);
            if (left <= 0) break;
            std::string msg;
            sockaddr_in from{};
            if (!u.recv(msg, from, std::min(left, 500))) {
                if (WaitForSingleObject(g_quitEvt, 0) == WAIT_OBJECT_0) return false;
                continue;
            }
            if (from.sin_addr.s_addr != dst.sin_addr.s_addr) continue;
            Json j;
            JsonParser::parse(msg, j);
            if (j.t != Json::Obj || idOf(j) != id) continue;
            if (const Json* e = j.get("error")) {
                double code = 0;
                e->num("code", code);
                err = std::string(method) + " error " + std::to_string(int(code)) + ": " + e->str("message");
                return false;
            }
            if (const Json* r = j.get("result")) { result = *r; return true; }
        }
        if (sleepOrQuit(300)) return false;
    }
    err = std::string(method) + ": no reply";
    return false;
}

// ---------------------------------------------------------------- polling
// Scaling quirks taken from ha-marstek-local-api (compatibility.py):
// hardware v2 firmware < 154 reports battery power in 0.1 W.
static bool isHw3(const std::string& device) {
    return device.find("3.0") != std::string::npos || device.find(" 3") != std::string::npos;
}

static void pollOnce(Udp& u, const Settings& st, int cycle) {
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(u_short(st.port));
    Snapshot s = snapCopy();
    s.ip = st.ip;
    if (inet_pton(AF_INET, st.ip.c_str(), &dst.sin_addr) != 1) {
        s.online = false;
        s.error = "Invalid IP address: " + st.ip;
        std::lock_guard<std::mutex> l(g_mx);
        g_snap = s;
        return;
    }

    // Live values are rebuilt every poll; identity and mode are kept.
    s.hasOngrid = s.hasOffgrid = s.hasBatP = s.hasPv = s.hasSoc = s.hasTemp = s.hasCt = false;
    bool anyOk = false;
    std::string lastErr;
    Json r;
    std::string err;

    if (s.device.empty() || cycle % 10 == 0) {
        if (rpc(u, dst, "Marstek.GetDevice", "{\"ble_mac\":\"0\"}", r, err)) {
            anyOk = true;
            s.device = r.str("device");
            double v = 0;
            if (r.num("ver", v)) s.fw = int(v);
        } else lastErr = err;
        if (sleepOrQuit(1000)) return;
    }

    bool esOk = false;
    if (rpc(u, dst, "ES.GetStatus", "{\"id\":0}", r, err)) {
        esOk = anyOk = true;
        s.hasOngrid = r.num("ongrid_power", s.ongrid);
        s.hasOffgrid = r.num("offgrid_power", s.offgrid);
        s.hasBatP = r.num("bat_power", s.batP);
        s.hasPv = r.num("pv_power", s.pv);
        s.hasSoc = r.num("bat_soc", s.soc);
        double cap = 0;
        if (r.num("bat_cap", cap) && cap > 0) { s.hasRated = true; s.ratedWh = cap; }
    } else lastErr = err;
    if (sleepOrQuit(1000)) return;

    if (rpc(u, dst, "Bat.GetStatus", "{\"id\":0}", r, err)) {
        anyOk = true;
        double v = 0;
        if (r.num("soc", v)) { s.hasSoc = true; s.soc = v; }
        s.hasTemp = r.num("bat_temp", s.temp);
        if (r.num("rated_capacity", v) && v > 0) { s.hasRated = true; s.ratedWh = v; }
    } else lastErr = err;

    // ES.GetMode also carries grid power and SOC: fallback for firmware
    // where ES.GetStatus does not answer (reported on Venus E v137/v139).
    if (!esOk || cycle % 5 == 0 || s.mode.empty()) {
        if (sleepOrQuit(1000)) return;
        if (rpc(u, dst, "ES.GetMode", "{\"id\":0}", r, err)) {
            anyOk = true;
            s.mode = r.str("mode");
            if (!s.hasOngrid) s.hasOngrid = r.num("ongrid_power", s.ongrid);
            if (!s.hasOffgrid) s.hasOffgrid = r.num("offgrid_power", s.offgrid);
            if (!s.hasSoc) s.hasSoc = r.num("bat_soc", s.soc);
            double ct = 0;
            if (r.num("ct_state", ct) && ct == 1) s.hasCt = r.num("total_power", s.ctTotal);
        } else if (!esOk) lastErr = err;
    }

    if (s.hasBatP) {
        bool hw3 = isHw3(s.device);
        if (!hw3 && s.fw > 0 && s.fw < 154) s.batP /= 10.0;
        if (std::fabs(s.batP) > 5000) s.batP /= 10.0;   // sanity: Venus units are <= 2.5 kW
    }
    if (s.hasTemp) while (s.temp > 90) s.temp /= 10.0;  // some BMS versions report 10x
    if (s.hasRated && (s.ratedWh < 300 || s.ratedWh > 100000)) s.hasRated = false;

    if (st.flipSigns) { s.ongrid = -s.ongrid; s.batP = -s.batP; }

    s.online = anyOk;
    s.error = anyOk ? std::string() : lastErr;
    if (anyOk) { s.everOnline = true; GetLocalTime(&s.updated); }
    std::lock_guard<std::mutex> l(g_mx);
    g_snap = s;
}

// Broadcast Marstek.GetDevice to every interface's subnet broadcast address
// plus 255.255.255.255, resending every 2 s for 6 s.
static void discover(Udp& u, int port) {
    std::vector<uint32_t> bcast{INADDR_BROADCAST};
    ULONG len = 0;
    GetAdaptersInfo(nullptr, &len);
    std::vector<char> buf(len ? len : 1);
    auto* ai = (IP_ADAPTER_INFO*)buf.data();
    if (len && GetAdaptersInfo(ai, &len) == NO_ERROR) {
        for (; ai; ai = ai->Next) {
            for (IP_ADDR_STRING* a = &ai->IpAddressList; a; a = a->Next) {
                in_addr ip{}, mask{};
                if (inet_pton(AF_INET, a->IpAddress.String, &ip) != 1) continue;
                if (inet_pton(AF_INET, a->IpMask.String, &mask) != 1) continue;
                if (ip.s_addr == 0) continue;
                uint32_t b = (ip.s_addr & mask.s_addr) | ~mask.s_addr;
                if (std::find(bcast.begin(), bcast.end(), b) == bcast.end()) bcast.push_back(b);
            }
        }
    }

    std::vector<Found> found;
    const std::string req = "{\"id\":0,\"method\":\"Marstek.GetDevice\",\"params\":{\"ble_mac\":\"0\"}}";
    for (int round = 0; round < 3; ++round) {
        for (uint32_t b : bcast) {
            sockaddr_in to{};
            to.sin_family = AF_INET;
            to.sin_port = htons(u_short(port));
            to.sin_addr.s_addr = b;
            u.send(to, req);
        }
        DWORD start = GetTickCount();
        for (;;) {
            int left = 2000 - int(GetTickCount() - start);
            if (left <= 0) break;
            std::string msg;
            sockaddr_in from{};
            if (!u.recv(msg, from, std::min(left, 500))) {
                if (WaitForSingleObject(g_quitEvt, 0) == WAIT_OBJECT_0) return;
                continue;
            }
            Json j;
            JsonParser::parse(msg, j);
            const Json* r = j.get("result");
            if (!r || idOf(j) != 0 || !r->get("ble_mac")) continue;
            char ipStr[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &from.sin_addr, ipStr, sizeof ipStr);
            Found f;
            f.ip = ipStr;
            f.device = r->str("device");
            f.mac = r->str("ble_mac");
            double v = 0;
            if (r->num("ver", v)) f.fw = int(v);
            bool dup = false;
            for (auto& e : found) dup = dup || e.ip == f.ip;
            if (!dup) found.push_back(f);
        }
    }
    std::lock_guard<std::mutex> l(g_mx);
    g_found = found;
}

static void worker() {
    Udp u;
    int cycle = 0;
    bool firstDiscovery = true;
    for (;;) {
        Settings st = settingsCopy();
        if (!u.open(st.port)) {
            { std::lock_guard<std::mutex> l(g_mx); g_snap.online = false; g_snap.error = "Cannot open UDP socket"; }
            PostMessageW(g_main, WM_APP_DATA, 0, 0);
            if (sleepOrQuit(5000)) return;
            continue;
        }
        bool wantDiscover = g_discoverReq.exchange(false) || (st.ip.empty() && firstDiscovery);
        if (wantDiscover) {
            firstDiscovery = false;
            { std::lock_guard<std::mutex> l(g_mx); g_discovering = true; }
            PostMessageW(g_main, WM_APP_DATA, 0, 0);
            discover(u, st.port);
            bool autoPicked = false;
            {
                std::lock_guard<std::mutex> l(g_mx);
                g_discovering = false;
                if (g_set.ip.empty() && g_found.size() == 1) {
                    g_set.ip = g_found[0].ip;
                    autoPicked = true;
                }
            }
            if (autoPicked) saveSettings();
            PostMessageW(g_main, WM_APP_DISCOVERED, autoPicked, 0);
            st = settingsCopy();
        }
        if (!st.ip.empty()) {
            pollOnce(u, st, cycle++);
        } else {
            std::lock_guard<std::mutex> l(g_mx);
            g_snap.online = false;
            g_snap.error = "No device set. Use Find devices or Set device IP.";
        }
        PostMessageW(g_main, WM_APP_DATA, 0, 0);

        HANDLE hs[2] = {g_quitEvt, g_wakeEvt};
        DWORD w = WaitForMultipleObjects(2, hs, FALSE, DWORD(st.intervalSec) * 1000);
        if (w == WAIT_OBJECT_0) return;
    }
}

// ---------------------------------------------------------------- presentation
enum class BatState { Unknown, Charging, Discharging, Idle };
static BatState batState(const Snapshot& s) {
    if (!s.online || !s.hasBatP) return BatState::Unknown;
    if (s.batP > 15) return BatState::Charging;
    if (s.batP < -15) return BatState::Discharging;
    return BatState::Idle;
}
static double gridIn(const Snapshot& s) { return s.hasOngrid && s.ongrid > 0 ? s.ongrid : 0; }
static double inverterOut(const Snapshot& s) {
    double v = 0;
    if (s.hasOngrid && s.ongrid < 0) v += -s.ongrid;
    if (s.hasOffgrid && s.offgrid > 0) v += s.offgrid;
    return v;
}
static COLORREF stateColor(const Snapshot& s) {
    switch (batState(s)) {
        case BatState::Charging: return RGB(46, 160, 67);
        case BatState::Discharging: return (s.hasSoc && s.soc < 15) ? RGB(210, 60, 50) : RGB(232, 140, 30);
        case BatState::Idle: return (s.hasSoc && s.soc < 15) ? RGB(210, 60, 50) : RGB(70, 120, 180);
        default: return RGB(110, 110, 110);
    }
}

static HICON makeIcon(const Snapshot& s) {
    int cx = GetSystemMetrics(SM_CXSMICON), cy = GetSystemMetrics(SM_CYSMICON);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = cx;
    bi.bmiHeader.biHeight = -cy;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HDC sdc = GetDC(nullptr);
    HBITMAP col = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HDC dc = CreateCompatibleDC(sdc);
    HGDIOBJ oldBmp = SelectObject(dc, col);

    RECT rc{0, 0, cx, cy};
    HBRUSH bg = CreateSolidBrush(RGB(38, 42, 50));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);

    std::wstring text;
    if (s.online && s.hasSoc) {
        int h = int(std::lround(cy * std::clamp(s.soc, 0.0, 100.0) / 100.0));
        RECT f{0, cy - h, cx, cy};
        HBRUSH fb = CreateSolidBrush(stateColor(s));
        FillRect(dc, &f, fb);
        DeleteObject(fb);
        text = std::to_wstring(int(std::lround(s.soc)));
    } else {
        text = s.everOnline ? L"!" : L"?";
    }

    int fh = text.size() >= 3 ? int(cy * 0.50) : int(cy * 0.70);
    HFONT font = CreateFontW(-fh, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                             ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    RECT tr = rc;
    OffsetRect(&tr, 1, 1);
    SetTextColor(dc, RGB(0, 0, 0));
    DrawTextW(dc, text.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
    SetTextColor(dc, RGB(255, 255, 255));
    DrawTextW(dc, text.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    GdiFlush();

    // Opaque, with rounded corners cut out.
    auto* px = (uint32_t*)bits;
    double r = cx / 5.0;
    for (int y = 0; y < cy; ++y)
        for (int x = 0; x < cx; ++x) {
            double dx = 0, dy = 0;
            if (x < r) dx = r - x - 0.5; else if (x >= cx - r) dx = x + 0.5 - (cx - r);
            if (y < r) dy = r - y - 0.5; else if (y >= cy - r) dy = y + 0.5 - (cy - r);
            uint32_t& p = px[y * cx + x];
            if (dx > 0 && dy > 0 && dx * dx + dy * dy > r * r) p = 0;
            else p |= 0xFF000000u;
        }

    SelectObject(dc, oldBmp);
    DeleteDC(dc);
    ReleaseDC(nullptr, sdc);
    std::vector<uint8_t> zeros(((cx + 15) / 16) * 2 * cy, 0);
    HBITMAP mask = CreateBitmap(cx, cy, 1, 1, zeros.data());
    ICONINFO ii{TRUE, 0, 0, mask, col};
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(col);
    return icon;
}

static std::wstring tooltip(const Snapshot& s, bool discovering) {
    if (discovering) return L"Marstek: searching the network…";
    if (!s.online) return L"Marstek: " + (s.error.empty() ? std::wstring(L"offline") : u2w(s.error));
    std::wstring t = L"Battery ";
    t += s.hasSoc ? std::to_wstring(int(std::lround(s.soc))) + L"%" : L"?";
    switch (batState(s)) {
        case BatState::Charging: t += L", charging " + fmtW(s.batP); break;
        case BatState::Discharging: t += L", discharging " + fmtW(s.batP); break;
        case BatState::Idle: t += L", idle"; break;
        default: break;
    }
    t += L"\nLine in " + fmtW(gridIn(s)) + L"\nInverter out " + fmtW(inverterOut(s));
    return t.substr(0, 127);
}

static void updateTray(DWORD msg) {
    Snapshot s = snapCopy();
    bool disc;
    { std::lock_guard<std::mutex> l(g_mx); disc = g_discovering; }
    HICON icon = makeIcon(s);
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = g_main;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = icon;
    wcsncpy(nid.szTip, tooltip(s, disc).c_str(), 127);
    Shell_NotifyIconW(msg, &nid);
    if (g_icon) DestroyIcon(g_icon);
    g_icon = icon;
}

static void balloon(const std::wstring& title, const std::wstring& text) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof nid;
    nid.hWnd = g_main;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    // Notifications show the app icon, large variant.
    static HICON big = (HICON)LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                         GetSystemMetrics(SM_CYICON), 0);
    nid.hBalloonIcon = big;
    nid.dwInfoFlags = big ? (NIIF_USER | NIIF_LARGE_ICON) : NIIF_INFO;
    wcsncpy(nid.szInfoTitle, title.c_str(), 63);
    wcsncpy(nid.szInfo, text.c_str(), 255);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// ---------------------------------------------------------------- popup panel
struct Row {
    std::wstring label, value;
    COLORREF color;
};

static std::vector<Row> popupRows(const Snapshot& s) {
    const COLORREF fg = RGB(230, 232, 236), dim = RGB(150, 155, 165);
    std::vector<Row> rows;
    if (!s.online && !s.everOnline) return rows;
    rows.push_back({L"Power line in", s.hasOngrid ? fmtW(gridIn(s)) : L"—", gridIn(s) > 0 ? RGB(120, 180, 255) : fg});
    std::wstring inv = (s.hasOngrid || s.hasOffgrid) ? fmtW(inverterOut(s)) : L"—";
    rows.push_back({L"Inverter out", inv, inverterOut(s) > 0 ? RGB(240, 170, 70) : fg});
    if (s.hasOffgrid && s.offgrid > 0)
        rows.push_back({L"   of which backup socket", fmtW(s.offgrid), dim});
    std::wstring bat = L"—";
    switch (batState(s)) {
        case BatState::Charging: bat = L"charging " + fmtW(s.batP); break;
        case BatState::Discharging: bat = L"discharging " + fmtW(s.batP); break;
        case BatState::Idle: bat = L"idle"; break;
        default: break;
    }
    rows.push_back({L"Battery", bat, batState(s) == BatState::Unknown ? dim : stateColor(s)});
    if (s.hasSoc && s.hasRated) {
        wchar_t b[64];
        swprintf(b, 64, L"%.2f of %.2f kWh", s.ratedWh * s.soc / 100000.0, s.ratedWh / 1000.0);
        rows.push_back({L"Energy stored", b, fg});
    }
    if (s.hasPv && (s.pv > 0 || s.device.find("VenusD") != std::string::npos || s.device.find("VenusA") != std::string::npos))
        rows.push_back({L"Solar", fmtW(s.pv), fg});
    if (s.hasCt)
        rows.push_back({L"House meter (CT)", (s.ctTotal < 0 ? L"-" : L"") + fmtW(s.ctTotal), fg});
    if (s.hasTemp) {
        wchar_t b[32];
        swprintf(b, 32, L"%.1f °C", s.temp);
        rows.push_back({L"Battery temperature", b, fg});
    }
    if (!s.mode.empty()) rows.push_back({L"Mode", u2w(s.mode), fg});
    return rows;
}

static SIZE popupSize(const Snapshot& s) {
    int rows = int(popupRows(s).size());
    return SIZE{S(320), S(16 + 30 + 56 + 10) + S(24) * rows + S(44)};
}

static void paintPopup(HWND hwnd, HDC hdcWin) {
    RECT cr;
    GetClientRect(hwnd, &cr);
    HDC dc = CreateCompatibleDC(hdcWin);
    HBITMAP bmp = CreateCompatibleBitmap(hdcWin, cr.right, cr.bottom);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(30, 33, 40));
    FillRect(dc, &cr, bg);
    DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);

    Snapshot s = snapCopy();
    Settings st = settingsCopy();
    bool disc;
    { std::lock_guard<std::mutex> l(g_mx); disc = g_discovering; }

    auto font = [](int px, int weight) {
        return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                           CLEARTYPE_QUALITY, 0, L"Segoe UI");
    };
    HFONT fTitle = font(15, FW_SEMIBOLD), fBig = font(34, FW_BOLD), fRow = font(13, FW_NORMAL),
          fSmall = font(11, FW_NORMAL);
    const int pad = S(16);
    int y = S(12);

    // Title + status dot
    SelectObject(dc, fTitle);
    SetTextColor(dc, RGB(235, 237, 240));
    std::wstring title = s.device.empty() ? L"Marstek power station" : L"Marstek " + u2w(s.device);
    RECT r{pad + S(16), y, cr.right - pad, y + S(24)};
    DrawTextW(dc, title.c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    COLORREF dot = s.online ? RGB(60, 190, 90) : (disc ? RGB(220, 180, 60) : RGB(200, 70, 60));
    HBRUSH db = CreateSolidBrush(dot);
    HGDIOBJ ob = SelectObject(dc, db);
    HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
    Ellipse(dc, pad, y + S(7), pad + S(10), y + S(17));
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(db);
    y += S(30);

    // SOC: big number + bar
    SelectObject(dc, fBig);
    SetTextColor(dc, RGB(255, 255, 255));
    std::wstring soc = s.hasSoc ? std::to_wstring(int(std::lround(s.soc))) + L" %" : L"—";
    r = {pad, y, pad + S(130), y + S(44)};
    DrawTextW(dc, soc.c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RECT bar{pad + S(135), y + S(16), cr.right - pad, y + S(30)};
    HBRUSH bb = CreateSolidBrush(RGB(55, 60, 70));
    FillRect(dc, &bar, bb);
    DeleteObject(bb);
    if (s.hasSoc) {
        RECT fill = bar;
        fill.right = bar.left + int((bar.right - bar.left) * std::clamp(s.soc, 0.0, 100.0) / 100.0);
        HBRUSH fbr = CreateSolidBrush(stateColor(s));
        FillRect(dc, &fill, fbr);
        DeleteObject(fbr);
    }
    y += S(56) + S(10);

    // Rows
    SelectObject(dc, fRow);
    auto rows = popupRows(s);
    for (auto& row : rows) {
        SetTextColor(dc, RGB(165, 170, 180));
        r = {pad, y, cr.right - pad, y + S(24)};
        DrawTextW(dc, row.label.c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(dc, row.color);
        DrawTextW(dc, row.value.c_str(), -1, &r, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        y += S(24);
    }

    // Footer
    SelectObject(dc, fSmall);
    std::wstring foot;
    COLORREF fc = RGB(130, 135, 145);
    if (disc) foot = L"Searching the network for devices…";
    else if (!s.online) { foot = s.error.empty() ? L"Offline" : u2w(s.error); fc = RGB(230, 110, 100); }
    if (s.everOnline) {
        wchar_t b[160];
        swprintf(b, 160, L"%ls:%d · fw %d · updated %02d:%02d:%02d", u2w(st.ip).c_str(), st.port, s.fw,
                 s.updated.wHour, s.updated.wMinute, s.updated.wSecond);
        foot = foot.empty() ? std::wstring(b) : foot + L"\n" + b;
    }
    r = {pad, cr.bottom - S(40), cr.right - pad, cr.bottom - S(6)};
    SetTextColor(dc, fc);
    DrawTextW(dc, foot.c_str(), -1, &r, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);

    DeleteObject(fTitle); DeleteObject(fBig); DeleteObject(fRow); DeleteObject(fSmall);
    BitBlt(hdcWin, 0, 0, cr.right, cr.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

static void placePopup() {
    if (!g_popup) return;
    SIZE sz = popupSize(snapCopy());
    POINT pt;
    GetCursorPos(&pt);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    RECT wa = mi.rcWork;
    int x = std::clamp<int>(pt.x - sz.cx / 2, wa.left + S(8), wa.right - sz.cx - S(8));
    int y = (pt.y > (wa.top + wa.bottom) / 2) ? wa.bottom - sz.cy - S(8) : wa.top + S(8);
    SetWindowPos(g_popup, HWND_TOPMOST, x, y, sz.cx, sz.cy, SWP_NOACTIVATE);
}

static LRESULT CALLBACK PopupProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(h, &ps);
            paintPopup(h, dc);
            EndPaint(h, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_ACTIVATE:
            if (LOWORD(w) == WA_INACTIVE) ShowWindow(h, SW_HIDE);
            return 0;
        case WM_KEYDOWN:
            if (w == VK_ESCAPE) ShowWindow(h, SW_HIDE);
            return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void togglePopup() {
    if (IsWindowVisible(g_popup)) { ShowWindow(g_popup, SW_HIDE); return; }
    placePopup();
    ShowWindow(g_popup, SW_SHOW);
    SetForegroundWindow(g_popup);
    InvalidateRect(g_popup, nullptr, FALSE);
}

// ---------------------------------------------------------------- IP dialog
enum { IDC_IP = 10, IDC_PORT = 11 };

static LRESULT CALLBACK IpDlgProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_COMMAND:
            if (LOWORD(w) == IDOK) {
                wchar_t ip[64], port[16];
                GetDlgItemTextW(h, IDC_IP, ip, 64);
                GetDlgItemTextW(h, IDC_PORT, port, 16);
                std::string ipU = w2u(ip);
                in_addr tmp{};
                int p = _wtoi(port);
                if (inet_pton(AF_INET, ipU.c_str(), &tmp) != 1 || p <= 0 || p > 65535) {
                    MessageBoxW(h, L"Enter an IPv4 address (e.g. 192.168.1.50) and a port 1-65535.", kAppName, MB_ICONWARNING);
                    return 0;
                }
                {
                    std::lock_guard<std::mutex> lk(g_mx);
                    bool changed = g_set.ip != ipU;
                    g_set.ip = ipU;
                    g_set.port = p;
                    if (changed) { g_snap = Snapshot(); }
                }
                saveSettings();
                SetEvent(g_wakeEvt);
                DestroyWindow(h);
            } else if (LOWORD(w) == IDCANCEL) {
                DestroyWindow(h);
            }
            return 0;
        case WM_CLOSE: DestroyWindow(h); return 0;
        case WM_DESTROY: g_ipDlg = nullptr; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void showIpDialog() {
    if (g_ipDlg) { SetForegroundWindow(g_ipDlg); return; }
    Settings st = settingsCopy();
    RECT rc{0, 0, S(300), S(130)};
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectEx(&rc, style, FALSE, WS_EX_DLGMODALFRAME);
    int w = rc.right - rc.left, hgt = rc.bottom - rc.top;
    int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2, y = (GetSystemMetrics(SM_CYSCREEN) - hgt) / 2;
    g_ipDlg = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"MarstekTrayIp", L"Marstek device", style,
                              x, y, w, hgt, nullptr, nullptr, g_inst, nullptr);
    NONCLIENTMETRICSW ncm{sizeof ncm};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0);
    static HFONT f = CreateFontIndirectW(&ncm.lfMessageFont);
    auto ctl = [&](const wchar_t* cls, const wchar_t* text, DWORD st2, int x2, int y2, int w2, int h2, int id, DWORD ex = 0) {
        HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | st2, S(x2), S(y2), S(w2), S(h2), g_ipDlg,
                                 (HMENU)(INT_PTR)id, g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
        return c;
    };
    ctl(L"STATIC", L"Device IP address:", 0, 12, 16, 120, 20, -1);
    HWND ipEdit = ctl(L"EDIT", u2w(st.ip).c_str(), WS_TABSTOP | ES_AUTOHSCROLL, 135, 13, 150, 22, IDC_IP, WS_EX_CLIENTEDGE);
    ctl(L"STATIC", L"UDP port:", 0, 12, 50, 120, 20, -1);
    ctl(L"EDIT", std::to_wstring(st.port).c_str(), WS_TABSTOP | ES_NUMBER, 135, 47, 70, 22, IDC_PORT, WS_EX_CLIENTEDGE);
    ctl(L"BUTTON", L"OK", WS_TABSTOP | BS_DEFPUSHBUTTON, 120, 90, 80, 26, IDOK);
    ctl(L"BUTTON", L"Cancel", WS_TABSTOP, 205, 90, 80, 26, IDCANCEL);
    ShowWindow(g_ipDlg, SW_SHOW);
    SetForegroundWindow(g_ipDlg);
    SetFocus(ipEdit);
    SendMessageW(ipEdit, EM_SETSEL, 0, -1);
}

// ---------------------------------------------------------------- tray menu
static void showMenu() {
    Settings st = settingsCopy();
    std::vector<Found> found;
    bool disc;
    { std::lock_guard<std::mutex> l(g_mx); found = g_found; disc = g_discovering; }

    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_SHOW, L"Show status");
    AppendMenuW(m, MF_STRING, ID_REFRESH, L"Refresh now");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    HMENU dev = CreatePopupMenu();
    if (found.empty()) AppendMenuW(dev, MF_STRING | MF_GRAYED, 0, L"(none found yet)");
    for (size_t i = 0; i < found.size() && i < 50; ++i) {
        wchar_t b[160];
        swprintf(b, 160, L"%ls  %ls  (fw %d)", u2w(found[i].device).c_str(), u2w(found[i].ip).c_str(), found[i].fw);
        AppendMenuW(dev, MF_STRING | (found[i].ip == st.ip ? MF_CHECKED : 0), ID_DEVICE_BASE + i, b);
    }
    AppendMenuW(dev, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(dev, MF_STRING | (disc ? MF_GRAYED : 0), ID_DISCOVER, disc ? L"Searching…" : L"Find devices on the network");
    AppendMenuW(dev, MF_STRING, ID_SET_IP, L"Set device IP…");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)dev, L"Device");

    HMENU iv = CreatePopupMenu();
    for (size_t i = 0; i < sizeof kIntervals / sizeof *kIntervals; ++i) {
        int sec = kIntervals[i];
        std::wstring label = sec < 60 ? std::to_wstring(sec) + L" seconds" : std::to_wstring(sec / 60) + (sec == 60 ? L" minute" : L" minutes");
        if (sec == 60) label += L" (recommended)";
        AppendMenuW(iv, MF_STRING | (st.intervalSec == sec ? MF_CHECKED : 0), ID_INTERVAL_BASE + i, label.c_str());
    }
    AppendMenuW(m, MF_POPUP, (UINT_PTR)iv, L"Update every");
    AppendMenuW(m, MF_STRING | (st.flipSigns ? MF_CHECKED : 0), ID_FLIP, L"Flip power direction");
    AppendMenuW(m, MF_STRING | (autostartEnabled() ? MF_CHECKED : 0), ID_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_main);
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, g_main, nullptr);
    PostMessageW(g_main, WM_NULL, 0, 0);
    DestroyMenu(m);  // destroys submenus too

    if (cmd == ID_SHOW) togglePopup();
    else if (cmd == ID_REFRESH) SetEvent(g_wakeEvt);
    else if (cmd == ID_DISCOVER) { g_discoverReq = true; SetEvent(g_wakeEvt); }
    else if (cmd == ID_SET_IP) showIpDialog();
    else if (cmd == ID_FLIP) {
        { std::lock_guard<std::mutex> l(g_mx); g_set.flipSigns = !g_set.flipSigns; }
        saveSettings();
        SetEvent(g_wakeEvt);
    } else if (cmd == ID_AUTOSTART) setAutostart(!autostartEnabled());
    else if (cmd == ID_EXIT) DestroyWindow(g_main);
    else if (cmd >= ID_INTERVAL_BASE && cmd < ID_INTERVAL_BASE + sizeof kIntervals / sizeof *kIntervals) {
        { std::lock_guard<std::mutex> l(g_mx); g_set.intervalSec = kIntervals[cmd - ID_INTERVAL_BASE]; }
        saveSettings();
        SetEvent(g_wakeEvt);
    } else if (cmd >= ID_DEVICE_BASE && cmd < ID_DEVICE_BASE + found.size()) {
        {
            std::lock_guard<std::mutex> l(g_mx);
            if (g_set.ip != found[cmd - ID_DEVICE_BASE].ip) g_snap = Snapshot();
            g_set.ip = found[cmd - ID_DEVICE_BASE].ip;
        }
        saveSettings();
        SetEvent(g_wakeEvt);
    }
}

// ---------------------------------------------------------------- main window
static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g_taskbarCreated && g_taskbarCreated) { updateTray(NIM_ADD); return 0; }
    switch (m) {
        case WM_APP_TRAY:
            if (l == WM_LBUTTONUP) togglePopup();
            else if (l == WM_RBUTTONUP) showMenu();
            return 0;
        case WM_APP_DATA:
            updateTray(NIM_MODIFY);
            if (IsWindowVisible(g_popup)) { placePopup(); InvalidateRect(g_popup, nullptr, FALSE); }
            return 0;
        case WM_APP_DISCOVERED: {
            size_t n;
            { std::lock_guard<std::mutex> lk(g_mx); n = g_found.size(); }
            Settings st = settingsCopy();
            if (w) balloon(kAppName, L"Found your device at " + u2w(st.ip) + L". Monitoring started.");
            else if (n == 0) balloon(kAppName, L"No Marstek device answered. Check that the Local API is enabled in the Marstek app, or set the IP by hand.");
            else balloon(kAppName, std::to_wstring(n) + L" device(s) found. Pick one under Device in the tray menu.");
            updateTray(NIM_MODIFY);
            return 0;
        }
        case WM_DESTROY: {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof nid;
            nid.hWnd = h;
            nid.uID = 1;
            Shell_NotifyIconW(NIM_DELETE, &nid);
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(h, m, w, l);
}

static void enableDpiAwareness() {
    using Fn = BOOL(WINAPI*)(HANDLE);
    auto fn = (Fn)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext");
    if (!fn || !fn((HANDLE)-4 /* PER_MONITOR_AWARE_V2 */)) SetProcessDPIAware();
    HDC dc = GetDC(nullptr);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY) / 96.0;
    ReleaseDC(nullptr, dc);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\MarstekTraySingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    g_inst = inst;
    enableDpiAwareness();
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    loadSettings();

    WNDCLASSEXW wc{sizeof wc};
    wc.hInstance = inst;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                 GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = L"MarstekTrayMain";
    RegisterClassExW(&wc);
    wc.lpfnWndProc = PopupProc;
    wc.lpszClassName = L"MarstekTrayPopup";
    wc.style = CS_DROPSHADOW;
    RegisterClassExW(&wc);
    wc.lpfnWndProc = IpDlgProc;
    wc.lpszClassName = L"MarstekTrayIp";
    wc.style = 0;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassExW(&wc);

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_main = CreateWindowExW(0, L"MarstekTrayMain", kAppName, 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_popup = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"MarstekTrayPopup", kAppName, WS_POPUP | WS_BORDER,
                              0, 0, S(320), S(300), nullptr, nullptr, inst, nullptr);

    {
        std::lock_guard<std::mutex> l(g_mx);
        g_discovering = g_set.ip.empty();
    }
    updateTray(NIM_ADD);

    g_wakeEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_quitEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::thread th(worker);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (g_ipDlg && IsDialogMessageW(g_ipDlg, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    SetEvent(g_quitEvt);
    th.join();
    if (g_icon) DestroyIcon(g_icon);
    WSACleanup();
    ReleaseMutex(single);
    CloseHandle(single);
    return 0;
}
