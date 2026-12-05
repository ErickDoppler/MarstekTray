// marstop: terminal dashboard for Marstek Venus power stations (Linux).
// Bluetooth through BlueZ (D-Bus) or Wi-Fi Local API; no libraries needed.
#include <atomic>
#include <chrono>
#include <clocale>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "model.h"

static const char* VERSION = "1.4.0";

// ================================================================ screen

namespace color {
constexpr uint32_t DEF = 0xFFFFFFFF;
constexpr uint32_t TEXT = 0xC8D3E6, DIM = 0x66728C, FAINT = 0x3A4258;
constexpr uint32_t CYAN = 0x00E5FF, BLUE = 0x4D8DFF, PURPLE = 0xA06BFF, MAGENTA = 0xFF2E97;
constexpr uint32_t YELLOW = 0xFCEE0A, GREEN = 0x3DFF8C, RED = 0xFF4060, ORANGE = 0xFF9F43;
}  // namespace color

static uint32_t mix(uint32_t a, uint32_t b, double t) {
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    auto ch = [&](int sh) { return uint32_t(((a >> sh) & 255) + (int(((b >> sh) & 255)) - int((a >> sh) & 255)) * t) << sh; };
    return ch(16) | ch(8) | ch(0);
}
// Gradient through several stops, t in 0..1.
static uint32_t grad(std::initializer_list<uint32_t> stops, double t) {
    std::vector<uint32_t> s(stops);
    if (s.size() == 1) return s[0];
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    double f = t * double(s.size() - 1);
    size_t i = size_t(f);
    if (i >= s.size() - 1) return s.back();
    return mix(s[i], s[i + 1], f - double(i));
}

struct Cell {
    std::string ch = " ";
    uint32_t fg = color::DEF;
    bool bold = false;
    bool operator!=(const Cell& o) const { return ch != o.ch || fg != o.fg || bold != o.bold; }
};

class Screen {
public:
    int w = 80, h = 24;
    bool truecolor = true, utf8 = true;

    void resize(int W, int H) { w = W; h = H; cells.assign(size_t(w * h), Cell()); last.clear(); }
    void clear() { for (auto& c : cells) c = Cell(); }

    // Writes UTF-8 text; one cell per code point. Returns the x after the text.
    int put(int x, int y, const std::string& t, uint32_t fg = color::TEXT, bool bold = false) {
        if (y < 0 || y >= h) return x;
        for (size_t i = 0; i < t.size();) {
            size_t n = 1;
            unsigned char c = uint8_t(t[i]);
            if (c >= 0xF0) n = 4; else if (c >= 0xE0) n = 3; else if (c >= 0xC0) n = 2;
            if (x >= 0 && x < w) {
                Cell& cell = cells[size_t(y * w + x)];
                cell.ch = t.substr(i, n);
                cell.fg = fg;
                cell.bold = bold;
            }
            x++;
            i += n;
        }
        return x;
    }
    void fill(int x, int y, int n, const std::string& g, uint32_t fg) { for (int k = 0; k < n; k++) put(x + k, y, g, fg); }

    // Rounded box with the title in the top border, btop style.
    void box(int x, int y, int bw, int bh, const std::string& title, uint32_t col) {
        if (bw < 4 || bh < 2) return;
        uint32_t line = mix(col, 0x000000, 0.45);
        const char *tl = utf8 ? "╭" : "+", *tr = utf8 ? "╮" : "+", *bl = utf8 ? "╰" : "+", *br = utf8 ? "╯" : "+";
        const char *hz = utf8 ? "─" : "-", *vt = utf8 ? "│" : "|";
        put(x, y, tl, line); put(x + bw - 1, y, tr, line);
        put(x, y + bh - 1, bl, line); put(x + bw - 1, y + bh - 1, br, line);
        fill(x + 1, y, bw - 2, hz, line);
        fill(x + 1, y + bh - 1, bw - 2, hz, line);
        for (int k = 1; k < bh - 1; k++) { put(x, y + k, vt, line); put(x + bw - 1, y + k, vt, line); }
        if (!title.empty()) {
            int tx = put(x + 2, y, utf8 ? "┤" : "[", line);
            tx = put(tx, y, title, col, true);
            put(tx, y, utf8 ? "├" : "]", line);
        }
    }

    // Emits only what changed since the last frame.
    void flush() {
        std::string out;
        out.reserve(size_t(w * h * 4));
        bool full = last.size() != cells.size();
        uint32_t curFg = 0xFEFEFEFE;
        int curBold = -1;
        for (int y = 0; y < h; y++) {
            int lastX = -2;
            for (int x = 0; x < w; x++) {
                const Cell& c = cells[size_t(y * w + x)];
                if (!full && !(c != last[size_t(y * w + x)])) continue;
                if (x != lastX + 1) out += "\x1b[" + std::to_string(y + 1) + ";" + std::to_string(x + 1) + "H";
                if (int(c.bold) != curBold) { out += c.bold ? "\x1b[1m" : "\x1b[22m"; curBold = c.bold; }
                if (c.fg != curFg) { out += sgr(c.fg); curFg = c.fg; }
                out += c.ch;
                lastX = x;
            }
        }
        out += "\x1b[0m";
        last = cells;
        if (!out.empty()) { ssize_t r = write(1, out.data(), out.size()); (void)r; }
    }
    void invalidate() { last.clear(); }

    // Developer aid (MARSTEK_TOP_DUMP=file.html): the current frame as coloured HTML.
    void dumpHtml(const char* path) const {
        FILE* f = fopen(path, "w");
        if (!f) return;
        // Every cell is a fixed-width box, so glyphs from fallback fonts keep the grid like a terminal.
        fprintf(f, "<!DOCTYPE html><meta charset=utf-8><style>"
                   "body{background:#0d1017;margin:0;padding:12px;color:#c8d3e6;font:15px 'DejaVu Sans Mono',Consolas,monospace}"
                   "div{height:1.165em;white-space:pre;display:flex}i{font-style:normal;width:9px;flex:none;"
                   "display:inline-block;overflow:visible;text-align:center}b{font-weight:bold}</style><body>");
        for (int y = 0; y < h; y++) {
            fputs("<div>", f);
            for (int x = 0; x < w; x++) {
                const Cell& c = cells[size_t(y * w + x)];
                std::string ch = c.ch == "<" ? "&lt;" : c.ch == ">" ? "&gt;" : c.ch == "&" ? "&amp;" : c.ch;
                if (c.fg == color::DEF || ch == " ") fprintf(f, "<i>%s</i>", ch.c_str());
                else fprintf(f, "<i style=\"color:#%06X\">%s%s%s</i>", c.fg, c.bold ? "<b>" : "", ch.c_str(), c.bold ? "</b>" : "");
            }
            fputs("</div>\n", f);
        }
        fclose(f);
    }

private:
    std::vector<Cell> cells, last;

    std::string sgr(uint32_t c) const {
        if (c == color::DEF) return "\x1b[39m";
        int r = int(c >> 16) & 255, g = int(c >> 8) & 255, b = int(c) & 255;
        if (truecolor) return "\x1b[38;2;" + std::to_string(r) + ";" + std::to_string(g) + ";" + std::to_string(b) + "m";
        auto q = [](int v) { return v < 48 ? 0 : v < 115 ? 1 : (v - 35) / 40; };
        return "\x1b[38;5;" + std::to_string(16 + 36 * q(r) + 6 * q(g) + q(b)) + "m";
    }
};

// ================================================================ big digits

// 3x5 pixel font; each pixel is drawn as two cells ("██").
static const char* glyph(char c) {
    switch (c) {
        case '0': return "####.##.##.####";
        case '1': return ".#.##..#..#.###";
        case '2': return "###..#####..###";
        case '3': return "###..#.##..####";
        case '4': return "#.##.####..#..#";
        case '5': return "####..###..####";
        case '6': return "####..####.####";
        case '7': return "###..#..#..#..#";
        case '8': return "####.#####.####";
        case '9': return "####.####..####";
        case '-': return "......###......";
        default: return "...............";
    }
}

static int bigWidth(const std::string& s) {
    int w = 0;
    for (char c : s) w += (c == '.' || c == ',') ? 3 : 7;
    return w > 0 ? w - 1 : 0;
}

static void bigText(Screen& sc, int x, int y, const std::string& s, bool online) {
    const char* full = sc.utf8 ? "█" : "#";
    for (char c : s) {
        if (c == '.' || c == ',') {
            sc.put(x, y + 4, sc.utf8 ? "██" : "##", online ? color::MAGENTA : color::DIM);
            x += 3;
            continue;
        }
        const char* g = glyph(c);
        for (int row = 0; row < 5; row++) {
            uint32_t col = online ? grad({color::CYAN, color::BLUE, color::PURPLE, color::MAGENTA}, row / 4.0) : color::DIM;
            for (int px = 0; px < 3; px++)
                if (g[row * 3 + px] == '#') { sc.put(x + px * 2, y + row, full, col); sc.put(x + px * 2 + 1, y + row, full, col); }
        }
        x += 7;
    }
}

// ================================================================ history

struct Sample { long long t; double out, in, soc; };

static std::string historyPath() {
    std::string dir;
    if (const char* x = getenv("XDG_CACHE_HOME"); x && *x) dir = x;
    else if (const char* hm = getenv("HOME")) dir = std::string(hm) + "/.cache";
    else dir = ".";
    return dir + "/marstop/history.csv";
}

static void loadHistory(std::deque<Sample>& hist) {
    std::ifstream f(historyPath());
    std::string line;
    long long since = nowEpochMs() - 24LL * 3600 * 1000;
    while (std::getline(f, line)) {
        Sample s{};
        if (sscanf(line.c_str(), "%lld,%lf,%lf,%lf", &s.t, &s.out, &s.in, &s.soc) == 4 && s.t >= since) hist.push_back(s);
    }
    while (hist.size() > 2000) hist.pop_front();
}

static void appendHistory(const Sample& s) {
    std::string p = historyPath();
    for (size_t i = 1; i < p.size(); i++) if (p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
    struct stat stt{};
    if (stat(p.c_str(), &stt) == 0 && stt.st_size > 512 * 1024) {   // keep the file small: drop the older half
        std::deque<Sample> h;
        loadHistory(h);
        std::ofstream f(p, std::ios::trunc);
        for (size_t i = h.size() / 2; i < h.size(); i++)
            f << h[i].t << ',' << h[i].out << ',' << h[i].in << ',' << h[i].soc << '\n';
    }
    std::ofstream f(p, std::ios::app);
    f << s.t << ',' << s.out << ',' << s.in << ',' << s.soc << '\n';
}

// Braille graph: `up` grows from the middle line upwards, `down` mirrors below it.
static void graph(Screen& sc, int x, int y, int gw, int gh, const std::deque<Sample>& hist, double scale) {
    if (gw < 2 || gh < 2) return;
    int upRows = gh / 2, downRows = gh - upRows;
    int cols = gw * 2;
    size_t n = hist.size();
    auto sampleAt = [&](int col) -> const Sample* {
        long idx = long(n) - long(cols) + col;   // newest at the right edge
        return idx >= 0 && idx < long(n) ? &hist[size_t(idx)] : nullptr;
    };
    static const int dotBit[2][4] = {{0, 1, 2, 6}, {3, 4, 5, 7}};   // [column][row from top]
    for (int cx = 0; cx < gw; cx++) {
        for (int part = 0; part < 2; part++) {
            int rows = part == 0 ? upRows : downRows;
            int dots = rows * 4;
            int hgt[2];
            for (int sub = 0; sub < 2; sub++) {
                const Sample* s = sampleAt(cx * 2 + sub);
                double v = s ? (part == 0 ? s->out : s->in) : 0;
                hgt[sub] = s ? int(std::lround(std::min(1.0, v / scale) * dots)) : 0;
                if (s && v > 0 && hgt[sub] == 0) hgt[sub] = 1;
            }
            for (int r = 0; r < rows; r++) {
                int bits = 0;
                for (int sub = 0; sub < 2; sub++)
                    for (int dr = 0; dr < 4; dr++) {
                        // distance of this dot from the middle line, in dots (1 = next to it)
                        int dist = part == 0 ? (rows - r) * 4 - dr : r * 4 + dr + 1;
                        if (dist <= hgt[sub]) bits |= 1 << dotBit[sub][dr];
                    }
                int cy = part == 0 ? y + r : y + upRows + r;
                double level = part == 0 ? double(rows - r) / rows : double(r + 1) / rows;
                uint32_t col = part == 0 ? grad({color::CYAN, color::PURPLE, color::MAGENTA}, level)
                                         : grad({color::BLUE, color::YELLOW, color::ORANGE}, level);
                if (bits) {
                    if (sc.utf8) {
                        char u[4] = {char(0xE2), char(0xA0 | ((bits >> 6) & 3)), char(0x80 | (bits & 0x3F)), 0};
                        sc.put(x + cx, cy, u, col);
                    } else {
                        sc.put(x + cx, cy, "#", col);
                    }
                } else if (part == 1 && r == 0) {
                    sc.put(x + cx, cy, sc.utf8 ? "⠁" : ".", color::FAINT);   // the middle line
                }
            }
        }
    }
}

// ================================================================ app state

struct App {
    std::mutex m;
    std::condition_variable cv;
    Settings st;
    Snapshot snap;
    std::deque<Sample> hist;
    bool busy = false, wantPoll = false, wantScan = false, quit = false;
    bool scanning = false, scanDone = false, autoPick = false;
    std::vector<Found> scanResult;
    std::string scanErr;
    long long nextPollAt = 0;      // steady ms
    std::string msg;
    long long msgUntil = 0;
    int wakeFd = -1;

    void wake() { char c = 1; ssize_t r = write(wakeFd, &c, 1); (void)r; }
};

static long long steadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static void worker(App* a) {
    std::unique_lock<std::mutex> lk(a->m);
    while (!a->quit) {
        auto until = std::chrono::steady_clock::time_point(std::chrono::milliseconds(a->nextPollAt));
        a->cv.wait_until(lk, until, [&] { return a->quit || a->wantPoll || a->wantScan || steadyMs() >= a->nextPollAt; });
        if (a->quit) break;
        if (a->wantScan) {
            a->wantScan = false;
            a->scanning = true;
            Settings st = a->st;
            lk.unlock();
            a->wake();
            std::vector<Found> res;
            std::string err;
            try { res = st.link == Link::Ble ? bleScan(8000) : wifiDiscover(st.port); }
            catch (const std::exception& e) { err = e.what(); }
            lk.lock();
            a->scanning = false;
            a->scanDone = true;
            a->scanResult = res;
            a->scanErr = err;
            a->wake();
            continue;
        }
        if (!a->wantPoll && steadyMs() < a->nextPollAt) continue;
        a->wantPoll = false;
        if (!a->st.hasDevice()) { a->nextPollAt = steadyMs() + 3600000; continue; }
        a->busy = true;
        Settings st = a->st;
        Snapshot prev = a->snap;
        lk.unlock();
        a->wake();
        Snapshot s = pollOnce(st, prev);
        lk.lock();
        a->snap = s;
        a->busy = false;
        if (s.online) {
            Sample smp{s.updated, powerOut(s), gridIn(s), s.soc ? *s.soc : -1};
            a->hist.push_back(smp);
            while (a->hist.size() > 2000) a->hist.pop_front();
            appendHistory(smp);
        }
        a->nextPollAt = steadyMs() + a->st.intervalSec * 1000LL;
        a->wake();
    }
}

// ================================================================ drawing

static uint32_t stateColor(const Snapshot& s) {
    if (!s.online) return color::DIM;
    bool low = s.soc && *s.soc < 15;
    switch (batState(s)) {
        case BatState::Charging: return color::GREEN;
        case BatState::Discharging: return low ? color::RED : color::MAGENTA;
        case BatState::Idle: return low ? color::RED : color::CYAN;
        default: return color::DIM;
    }
}

static std::string fmt(const char* f, double v) { char b[64]; snprintf(b, sizeof b, f, v); return b; }

struct Ui {
    bool prompt = false;           // typing an IP address
    std::string promptText;
    bool picking = false;          // choosing from scan results
};

static void draw(Screen& sc, App& a, Ui& ui) {
    std::lock_guard<std::mutex> lk(a.m);
    const Snapshot& s = a.snap;
    const Settings& st = a.st;
    sc.clear();
    int W = sc.w, H = sc.h;
    if (W < 60 || H < 18) {
        sc.put(0, 0, "marstop needs at least 60x18 characters.", color::YELLOW, true);
        sc.put(0, 1, "Make the terminal bigger, or press q to quit.", color::TEXT);
        return;
    }
    const char* dot = sc.utf8 ? "●" : "*";

    // ---- header: the status on the right first, then the left parts that still fit
    std::string status;
    uint32_t stc;
    if (a.scanning) { status = "SEARCHING…"; stc = color::YELLOW; }
    else if (a.busy) { status = "UPDATING…"; stc = color::YELLOW; }
    else if (s.online) { status = "LINK OK " + clockText(s.updated); stc = color::GREEN; }
    else if (s.everOnline) { status = "SIGNAL LOST " + clockText(s.updated); stc = color::RED; }
    else { status = "NO DATA"; stc = color::RED; }
    std::string next;
    if (!a.busy && !a.scanning && st.hasDevice()) {
        long long left = (a.nextPollAt - steadyMs()) / 1000;
        if (left >= 0 && left < 100000) next = "  next " + std::to_string(left) + "s";
    }
    int rx = W - 1 - int(status.size()) - int(next.size()) - 2;
    if (a.scanning || a.busy) rx += 2;   // "…" is one cell but three bytes
    sc.put(rx, 0, dot, stc);
    int ex = sc.put(rx + 2, 0, status, stc, true);
    sc.put(ex, 0, next, color::DIM);

    int x = sc.put(1, 0, "mars", color::CYAN, true);
    x = sc.put(x, 0, "top", color::MAGENTA, true);
    std::string where = st.link == Link::Ble ? "BLE " + (st.bleName.empty() ? st.bleAddr : st.bleName)
                                             : "Wi-Fi " + st.ip + ":" + std::to_string(st.port);
    std::string dev = s.device.empty() ? "Marstek power station" : "Marstek " + s.device;
    std::string fw = s.fw ? "fw " + std::to_string(s.fw) : "";
    auto fits = [&](const std::string& t) { return x + 2 + int(t.size()) < rx - 1; };
    if (fits(dev)) x = sc.put(x + 2, 0, dev, color::TEXT, true);
    if (fits(where)) x = sc.put(x + 2, 0, where, color::DIM);
    if (!fw.empty() && fits(fw)) sc.put(x + 2, 0, fw, color::DIM);

    // ---- layout
    int topH = 11;
    int batW = std::max(34, W * 38 / 100);
    int powW = W - batW;
    int histY = 1 + topH;
    int histH = H - histY - 1;

    // ---- power out
    sc.box(0, 1, powW, topH, "power out", color::CYAN);
    bool has = hasPowerOut(s);
    double out = powerOut(s);
    std::string num = !has ? "----" : out >= 1000 ? fmt("%.2f", out / 1000) : fmt("%.0f", out);
    std::string unit = has && out >= 1000 ? "kW" : "W";
    int bw = bigWidth(num);
    int bx = std::max(2, (powW - bw - 4) / 2);
    sc.put(2, 2, "TOTAL LOAD", color::DIM);
    bigText(sc, bx, 3, num, s.online);
    sc.put(bx + bw + 2, 7, unit, s.online ? color::YELLOW : color::DIM, true);
    // flow line
    int fy = 9;
    int fx = sc.put(2, fy, "line in ", color::DIM);
    fx = sc.put(fx, fy, s.ongrid ? fmtW(gridIn(s)) : "—", gridIn(s) > 0 ? color::BLUE : color::TEXT, true);
    fx = sc.put(fx, fy, sc.utf8 ? "  ▸ house " : "  > house ", color::DIM);
    fx = sc.put(fx, fy, s.ongrid ? fmtW(toHouse(s)) : "—", toHouse(s) > 0 ? color::ORANGE : color::TEXT, true);
    fx = sc.put(fx, fy, sc.utf8 ? "  ▸ backup " : "  > backup ", color::DIM);
    sc.put(fx, fy, s.offgrid ? fmtW(*s.offgrid) : "—", s.offgrid && *s.offgrid > 0 ? color::ORANGE : color::TEXT, true);

    // ---- battery
    uint32_t acc = stateColor(s);
    sc.box(powW, 1, batW, topH, "battery", acc == color::DIM ? color::GREEN : acc);
    int ix = powW + 2, iw = batW - 4;
    std::string socT = s.soc ? fmt("%.0f%%", *s.soc) : "--%";
    sc.put(ix, 2, socT, acc, true);
    int mx = ix + 6, mw = iw - 6;
    double frac = s.soc ? *s.soc / 100.0 : 0;
    int filled = int(std::lround(frac * mw));
    for (int k = 0; k < mw; k++) {
        uint32_t c = k < filled ? (s.online ? grad({color::RED, color::YELLOW, color::GREEN}, double(k) / std::max(1, mw - 1)) : color::DIM)
                                : color::FAINT;
        sc.put(mx + k, 2, sc.utf8 ? "■" : (k < filled ? "#" : "."), c);
    }
    int rr = 4;
    BatState bs = batState(s);
    std::string stateT;
    if (!s.online && s.everOnline) stateT = "offline";
    else if (bs == BatState::Charging) stateT = std::string(sc.utf8 ? "▲ " : "+ ") + "charging " + fmtW(*s.batP);
    else if (bs == BatState::Discharging) stateT = std::string(sc.utf8 ? "▼ " : "- ") + "discharging " + fmtW(*s.batP);
    else if (bs == BatState::Idle) stateT = std::string(sc.utf8 ? "■ " : "= ") + "idle";
    else stateT = "—";
    sc.put(ix, rr++, stateT, acc, true);
    if (s.online) {
        if (auto e = batteryEta(s)) {
            int ex2 = sc.put(ix, rr, etaLabel(*e) + " ", color::DIM);
            sc.put(ex2, rr, etaText(*e), acc, true);
        }
    }
    rr++;
    auto row = [&](const std::string& k, const std::string& v, uint32_t vc = color::TEXT) {
        if (rr >= topH) return;
        sc.put(ix, rr, k, color::DIM);
        sc.put(ix + 9, rr, v, vc);
        rr++;
    };
    if (s.ratedWh || s.remainWh) {
        double rated = s.ratedWh ? *s.ratedWh : 0;
        double stored = s.remainWh ? *s.remainWh : (s.soc ? rated * *s.soc / 100 : 0);
        row("stored", rated > 0 ? fmt("%.2f", stored / 1000) + " / " + fmt("%.2f kWh", rated / 1000) : fmt("%.2f kWh", stored / 1000));
    }
    if (s.temp) row("temp", fmt("%.1f °C", *s.temp), *s.temp > 45 ? color::RED : color::TEXT);
    if (s.pv && *s.pv > 0) row("solar", fmtW(*s.pv), color::YELLOW);
    if (s.ctTotal) row("CT", (*s.ctTotal < 0 ? "-" : "") + fmtW(*s.ctTotal));
    if (!s.mode.empty()) row("mode", s.mode);

    // ---- history
    if (histH >= 5) {
        double peak = 100;
        int cols = (W - 4) * 2;
        for (size_t i = a.hist.size() > size_t(cols) ? a.hist.size() - size_t(cols) : 0; i < a.hist.size(); i++)
            peak = std::max(peak, std::max(a.hist[i].out, a.hist[i].in));
        sc.box(0, histY, W, histH, "history", color::PURPLE);
        int tx = sc.put(14, histY, sc.utf8 ? "▲ power out" : "^ power out", color::MAGENTA);
        tx = sc.put(tx + 3, histY, sc.utf8 ? "▼ line in" : "v line in", color::YELLOW);
        tx = sc.put(tx + 3, histY, "scale " + fmtW(peak), color::DIM);
        sc.put(tx + 3, histY, std::to_string(st.intervalSec) + " s/dot", color::DIM);
        graph(sc, 2, histY + 1, W - 4, histH - 2, a.hist, peak);
        if (a.hist.empty()) sc.put(4, histY + histH / 2, "collecting… one dot per reading", color::DIM);
    }

    // ---- footer
    int y = H - 1;
    long long nowS = steadyMs();
    if (ui.prompt) {
        int px = sc.put(1, y, "Station IP (Wi-Fi), Enter to save, Esc to cancel: ", color::YELLOW, true);
        sc.put(px, y, ui.promptText + (sc.utf8 ? "▌" : "_"), color::TEXT, true);
    } else if (!a.msg.empty() && nowS < a.msgUntil) {
        sc.put(1, y, a.msg, color::YELLOW, true);
    } else if (!s.online && !s.error.empty() && !a.busy) {
        sc.put(1, y, s.error.substr(0, size_t(W - 2)), color::RED);
    } else {
        int kx = 1;
        auto key = [&](const char* k, const std::string& label) {
            kx = sc.put(kx, y, k, color::YELLOW, true);
            kx = sc.put(kx + 1, y, label, color::DIM) + 2;
        };
        key("q", "quit");
        key("r", "refresh");
        key("s", "search");
        key("c", st.link == Link::Ble ? "use Wi-Fi" : "use Bluetooth");
        key("i", "set IP");
        key("+-", "every " + std::to_string(st.intervalSec) + "s");
        key("f", st.flip ? "flip: on" : "flip: off");
        key("d", "diagnostics");
    }

    // ---- scan results overlay
    if (a.scanning || ui.picking) {
        int ow = std::min(W - 4, 60);
        int n = int(a.scanResult.size());
        int oh = a.scanning ? 5 : std::max(5, n + 4);
        int ox = (W - ow) / 2, oy = std::max(2, (H - oh) / 2);
        for (int yy = oy; yy < oy + oh; yy++) sc.fill(ox, yy, ow, " ", color::TEXT);
        sc.box(ox, oy, ow, oh, a.scanning ? "searching" : "choose your station", color::YELLOW);
        if (a.scanning) {
            sc.put(ox + 2, oy + 2, st.link == Link::Ble ? "Looking for the station over Bluetooth (8 s)…"
                                                        : "Looking for the station on the network…", color::TEXT);
        } else if (!a.scanErr.empty()) {
            sc.put(ox + 2, oy + 2, a.scanErr.substr(0, size_t(ow - 4)), color::RED);
        } else if (n == 0) {
            sc.put(ox + 2, oy + 2, st.link == Link::Ble ? "No station found. In range? Marstek app closed?"
                                                        : "No station found. Local API on? Or press i.", color::RED);
        } else {
            for (int k = 0; k < n && k < 9; k++) {
                const Found& f = a.scanResult[size_t(k)];
                int lx = sc.put(ox + 2, oy + 2 + k, std::to_string(k + 1), color::YELLOW, true);
                lx = sc.put(lx + 2, oy + 2 + k, f.name, color::TEXT, true);
                sc.put(lx + 2, oy + 2 + k, f.ble ? f.address + "  " + std::to_string(f.rssi) + " dBm" : f.address, color::DIM);
            }
        }
        if (!a.scanning) sc.put(ox + 2, oy + oh - 1, n ? " 1-9 choose, Esc close " : " Esc close ", color::DIM);
    }
}

// ================================================================ terminal

static termios origTerm;
static bool termRaw = false;
static int sigPipe[2] = {-1, -1};

static void restoreTerm() {
    if (!termRaw) return;
    tcsetattr(0, TCSAFLUSH, &origTerm);
    const char* s = "\x1b[0m\x1b[?25h\x1b[?1049l";
    ssize_t r = write(1, s, strlen(s)); (void)r;
    termRaw = false;
}

static void onSignal(int sig) {
    char c = char(sig);
    ssize_t r = write(sigPipe[1], &c, 1); (void)r;
}

static void termSize(int& w, int& h) {
    winsize ws{};
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) { w = ws.ws_col; h = ws.ws_row; }
}

static bool localeUtf8() {
    const char* l = setlocale(LC_CTYPE, "");
    std::string s = l ? l : "";
    for (const char* v : {"LC_ALL", "LC_CTYPE", "LANG"}) if (const char* e = getenv(v)) s += e;
    for (auto& c : s) c = char(tolower(c));
    return s.find("utf-8") != std::string::npos || s.find("utf8") != std::string::npos;
}

static void writeDiagnostics(App& a) {
    std::lock_guard<std::mutex> lk(a.m);
    std::string p = std::string(getenv("HOME") ? getenv("HOME") : ".") + "/marstop-diagnostics.txt";
    std::ofstream f(p);
    const Snapshot& s = a.snap;
    auto o = [](const OptD& v) { return v ? std::to_string(*v) : std::string("-"); };
    f << "marstop " << VERSION << " diagnostics, last update " << clockText(s.updated) << "\n";
    f << (a.st.link == Link::Ble ? "Link: Bluetooth " + a.st.bleName + " " + a.st.bleAddr : "Link: Wi-Fi " + a.st.ip + ":" + std::to_string(a.st.port));
    f << ", device " << s.device << ", fw " << s.fw << "\n";
    f << "Decoded: online=" << s.online << " soc=" << o(s.soc) << " ac_grid_side=" << o(s.ongrid) << " backup=" << o(s.offgrid)
      << " battery=" << o(s.batP) << " temp=" << o(s.temp) << " flip=" << a.st.flip << "\n";
    f << "Error: " << (s.error.empty() ? "-" : s.error) << "\n";
    if (a.st.link == Link::Ble) f << hexDump("Status 0x03", s.raw03) << hexDump("Battery 0x14", s.raw14);
    a.msg = "Diagnostics saved to " + p;
    a.msgUntil = steadyMs() + 6000;
}

static void choose(App& a, const Found& f) {
    // called with a.m held
    if (f.ble) { a.st.link = Link::Ble; a.st.bleAddr = f.address; a.st.bleName = f.name; }
    else { a.st.link = Link::Wifi; a.st.ip = f.address; }
    a.st.save();
    a.snap = Snapshot();
    a.wantPoll = true;
    a.msg = "Using " + f.name;
    a.msgUntil = steadyMs() + 4000;
    a.cv.notify_all();
}

static int runUi(App& a) {
    if (!isatty(0) || !isatty(1)) { fprintf(stderr, "marstop: needs a terminal (try --once or --json)\n"); return 2; }
    Screen sc;
    sc.utf8 = localeUtf8();
    const char* ct = getenv("COLORTERM");
    sc.truecolor = ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"));
    if (const char* force = getenv("MARSTEK_TOP_COLORS")) sc.truecolor = strcmp(force, "256") != 0;

    if (pipe2(sigPipe, O_CLOEXEC | O_NONBLOCK) != 0) return 2;
    int wake[2];
    if (pipe2(wake, O_CLOEXEC | O_NONBLOCK) != 0) return 2;
    a.wakeFd = wake[1];

    tcgetattr(0, &origTerm);
    termios raw = origTerm;
    raw.c_lflag &= ~tcflag_t(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(0, TCSAFLUSH, &raw);
    termRaw = true;
    atexit(restoreTerm);
    struct sigaction sa{};
    sa.sa_handler = onSignal;
    sigaction(SIGWINCH, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGHUP, &sa, nullptr);
    const char* enter = "\x1b[?1049h\x1b[?25l\x1b[2J";
    ssize_t wr = write(1, enter, strlen(enter)); (void)wr;

    int w = 80, h = 24;
    termSize(w, h);
    sc.resize(w, h);

    std::thread th(worker, &a);
    {
        std::lock_guard<std::mutex> lk(a.m);
        if (!a.st.hasDevice()) { a.wantScan = true; a.autoPick = true; }
        else a.wantPoll = true;
        a.cv.notify_all();
    }
    Ui ui;
    bool running = true;
    while (running) {
        {
            std::lock_guard<std::mutex> lk(a.m);
            if (a.scanDone) {
                a.scanDone = false;
                if (a.autoPick && a.scanErr.empty() && a.scanResult.size() == 1) choose(a, a.scanResult[0]);
                else ui.picking = true;
                a.autoPick = false;
            }
        }
        draw(sc, a, ui);
        sc.flush();

        pollfd fds[3] = {{0, POLLIN, 0}, {sigPipe[0], POLLIN, 0}, {wake[0], POLLIN, 0}};
        int r = poll(fds, 3, 1000 - int(nowEpochMs() % 1000));   // wake on the second, for the countdown
        if (r <= 0) continue;
        char buf[64];
        if (fds[2].revents) while (read(wake[0], buf, sizeof buf) > 0) {}
        if (fds[1].revents) {
            ssize_t n = read(sigPipe[0], buf, sizeof buf);
            for (ssize_t k = 0; k < n; k++) {
                if (buf[k] == SIGWINCH) { termSize(w, h); sc.resize(w, h); ssize_t r2 = write(1, "\x1b[2J", 4); (void)r2; }
                else running = false;
            }
        }
        if (fds[0].revents) {
            ssize_t n = read(0, buf, sizeof buf);
            if (n <= 0) continue;
            std::lock_guard<std::mutex> lk(a.m);
            bool escSeq = n > 1 && buf[0] == 27;   // arrow keys etc.: ignore
            for (ssize_t k = 0; k < n && !escSeq; k++) {
                char c = buf[k];
                if (ui.prompt) {
                    if (c == 27) ui.prompt = false;
                    else if (c == '\r' || c == '\n') {
                        ui.prompt = false;
                        if (!ui.promptText.empty()) {
                            Found f; f.address = ui.promptText; f.name = ui.promptText;
                            choose(a, f);
                        }
                    } else if ((c == 127 || c == 8) && !ui.promptText.empty()) ui.promptText.pop_back();
                    else if ((isdigit(uint8_t(c)) || c == '.') && ui.promptText.size() < 15) ui.promptText += c;
                    continue;
                }
                if (ui.picking) {
                    if (c >= '1' && c <= '9' && size_t(c - '1') < a.scanResult.size()) { choose(a, a.scanResult[size_t(c - '1')]); ui.picking = false; }
                    else if (c == 27 || c == 'q') ui.picking = false;
                    continue;
                }
                switch (c) {
                    case 'q': case 'Q': case 27: running = false; break;
                    case 'r': case 'R': a.wantPoll = true; a.cv.notify_all(); break;
                    case 's': case 'S': if (!a.scanning) { a.wantScan = true; a.cv.notify_all(); } break;
                    case 'c': case 'C':
                        a.st.link = a.st.link == Link::Ble ? Link::Wifi : Link::Ble;
                        a.st.save();
                        a.snap = Snapshot();
                        if (a.st.hasDevice()) a.wantPoll = true; else { a.wantScan = true; a.autoPick = true; }
                        a.cv.notify_all();
                        break;
                    case 'i': case 'I': ui.prompt = true; ui.promptText = a.st.ip; break;
                    case 'f': case 'F': a.st.flip = !a.st.flip; a.st.save(); a.wantPoll = true; a.cv.notify_all(); break;
                    case '+': case '=': case '-': case '_': {
                        static const int steps[] = {30, 60, 120, 300, 600};
                        int idx = 0;
                        while (idx < 4 && steps[idx] < a.st.intervalSec) idx++;
                        idx = (c == '+' || c == '=') ? std::min(4, idx + 1) : std::max(0, idx - 1);
                        a.st.intervalSec = steps[idx];
                        a.st.save();
                        a.nextPollAt = std::min(a.nextPollAt, steadyMs() + a.st.intervalSec * 1000LL);
                        a.cv.notify_all();
                        break;
                    }
                    case 'd': case 'D': {
                        a.m.unlock();
                        writeDiagnostics(a);
                        a.m.lock();
                        break;
                    }
                }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lk(a.m);
        a.quit = true;
        a.cv.notify_all();
    }
    restoreTerm();
    if (const char* dump = getenv("MARSTEK_TOP_DUMP")) sc.dumpHtml(dump);
    th.detach();   // may be inside a Bluetooth exchange; the process exits anyway
    return 0;
}

// ================================================================ command line

static void usage() {
    printf("marstop %s - terminal monitor for Marstek Venus power stations\n\n"
           "  marstop                     dashboard (first run searches for the station)\n"
           "  marstop --scan              list stations over Bluetooth (add --wifi-scan for the LAN)\n"
           "  marstop --ble ADDR [--name MST_VNSE3_xxxx]   use this station over Bluetooth\n"
           "  marstop --wifi IP[:PORT]                     use the Local API over Wi-Fi\n"
           "  marstop --once | --json     read once, print, exit (for scripts)\n"
           "  --interval SECONDS          time between readings (default 60)\n"
           "  --flip                      flip the power direction\n\n"
           "Settings: %s\nHistory:  %s\n",
           VERSION, Settings::path().c_str(), historyPath().c_str());
}

static void printScan(const std::vector<Found>& v) {
    if (v.empty()) { printf("No station found.\n"); return; }
    for (auto& f : v)
        if (f.ble) printf("%-20s %s  %d dBm\n", f.name.c_str(), f.address.c_str(), f.rssi);
        else printf("%-20s %s  fw %d\n", f.name.c_str(), f.address.c_str(), f.fw);
}

static std::string jsonNum(const OptD& v) { return v ? fmt("%.1f", *v) : "null"; }

int main(int argc, char** argv) {
    App a;
    a.st.load();
    loadHistory(a.hist);
    bool once = false, json = false, changed = false;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", arg.c_str()); exit(2); }
            return argv[++i];
        };
        if (arg == "-h" || arg == "--help") { usage(); return 0; }
        else if (arg == "--version") { printf("marstop %s\n", VERSION); return 0; }
        else if (arg == "--scan" || arg == "--wifi-scan") {
            try { printScan(arg == "--scan" ? bleScan(8000) : wifiDiscover(a.st.port)); }
            catch (const std::exception& e) { fprintf(stderr, "%s\n", e.what()); return 1; }
            return 0;
        }
        else if (arg == "--ble") {
            a.st.link = Link::Ble;
            a.st.bleAddr = next();
            for (auto& c : a.st.bleAddr) c = char(toupper(c));
            changed = true;
        }
        else if (arg == "--name") { a.st.bleName = next(); changed = true; }
        else if (arg == "--wifi") {
            std::string v = next();
            size_t colon = v.find(':');
            a.st.link = Link::Wifi;
            a.st.ip = v.substr(0, colon);
            if (colon != std::string::npos) a.st.port = atoi(v.c_str() + colon + 1);
            changed = true;
        }
        else if (arg == "--interval") { a.st.intervalSec = std::max(10, atoi(next().c_str())); changed = true; }
        else if (arg == "--flip") { a.st.flip = true; changed = true; }
        else if (arg == "--once") once = true;
        else if (arg == "--json") json = true;
        else { fprintf(stderr, "Unknown option %s (see --help)\n", arg.c_str()); return 2; }
    }
    // A Bluetooth address without a name: look the name up (it selects the decoder).
    if (a.st.link == Link::Ble && !a.st.bleAddr.empty() && a.st.bleName.empty()) {
        try {
            for (auto& f : bleScan(8000)) if (f.address == a.st.bleAddr) a.st.bleName = f.name;
        } catch (...) {}
        if (a.st.bleName.empty()) { fprintf(stderr, "Could not find %s; give its name with --name\n", a.st.bleAddr.c_str()); return 1; }
    }
    if (changed) a.st.save();

    if (once || json) {
        if (!a.st.hasDevice()) { fprintf(stderr, "No station set. Run marstop once, or use --ble / --wifi.\n"); return 1; }
        Snapshot s = pollOnce(a.st, Snapshot());
        if (json) {
            printf("{\"online\":%s,\"device\":\"%s\",\"fw\":%d,\"soc\":%s,\"power_out\":%s,\"line_in\":%s,"
                   "\"to_house\":%s,\"backup\":%s,\"battery\":%s,\"temp\":%s,\"stored_wh\":%s,\"rated_wh\":%s,\"error\":\"%s\"}\n",
                   s.online ? "true" : "false", s.device.c_str(), s.fw, jsonNum(s.soc).c_str(),
                   hasPowerOut(s) ? fmt("%.0f", powerOut(s)).c_str() : "null",
                   s.ongrid ? fmt("%.0f", gridIn(s)).c_str() : "null", s.ongrid ? fmt("%.0f", toHouse(s)).c_str() : "null",
                   jsonNum(s.offgrid).c_str(), jsonNum(s.batP).c_str(), jsonNum(s.temp).c_str(),
                   jsonNum(s.remainWh).c_str(), jsonNum(s.ratedWh).c_str(), s.error.c_str());
        } else if (!s.online) {
            fprintf(stderr, "%s\n", s.error.c_str());
        } else {
            printf("%s  %s%%  power out %s  line in %s  battery %s",
                   s.device.c_str(), s.soc ? fmt("%.0f", *s.soc).c_str() : "--", fmtW(powerOut(s)).c_str(),
                   fmtW(gridIn(s)).c_str(), s.batP ? ((*s.batP >= 0 ? "+" : "-") + fmtW(*s.batP)).c_str() : "--");
            if (s.temp) printf("  %.1f °C", *s.temp);
            printf("\n");
        }
        return s.online ? 0 : 1;
    }
    return runUi(a);
}
