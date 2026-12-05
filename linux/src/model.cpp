#include "model.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <stdexcept>
#include <sys/stat.h>

// ---------------------------------------------------------------- settings

std::string Settings::path() {
    std::string dir;
    if (const char* x = getenv("XDG_CONFIG_HOME"); x && *x) dir = x;
    else if (const char* h = getenv("HOME")) dir = std::string(h) + "/.config";
    else dir = ".";
    return dir + "/marstop/config";
}

bool Settings::load() {
    std::ifstream f(path());
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "link") link = v == "wifi" ? Link::Wifi : Link::Ble;
        else if (k == "ip") ip = v;
        else if (k == "port") port = std::max(1, std::min(65535, atoi(v.c_str())));
        else if (k == "ble_addr") bleAddr = v;
        else if (k == "ble_name") bleName = v;
        else if (k == "interval") intervalSec = std::max(10, atoi(v.c_str()));
        else if (k == "flip") flip = v == "1";
    }
    return true;
}

bool Settings::save() const {
    std::string p = path();
    for (size_t i = 1; i < p.size(); i++)
        if (p[i] == '/') mkdir(p.substr(0, i).c_str(), 0755);
    std::ofstream f(p);
    if (!f) return false;
    f << "# marstop settings\n"
      << "link=" << (link == Link::Wifi ? "wifi" : "ble") << "\n"
      << "ip=" << ip << "\nport=" << port << "\n"
      << "ble_addr=" << bleAddr << "\nble_name=" << bleName << "\n"
      << "interval=" << intervalSec << "\nflip=" << (flip ? 1 : 0) << "\n";
    return bool(f);
}

// ---------------------------------------------------------------- formatting

std::string fmtW(double w) {
    char b[32];
    double a = std::fabs(w);
    if (a >= 1000) snprintf(b, sizeof b, "%.2f kW", a / 1000);
    else snprintf(b, sizeof b, "%.0f W", a);
    return b;
}

long long nowEpochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string clockText(long long ms) {
    if (ms <= 0) return "--:--:--";
    time_t t = time_t(ms / 1000);
    tm lt{};
    localtime_r(&t, &lt);
    char b[16];
    strftime(b, sizeof b, "%H:%M:%S", &lt);
    return b;
}

std::string hexDump(const char* title, const std::vector<uint8_t>& b) {
    std::string s;
    char line[96];
    snprintf(line, sizeof line, "%s (%zu bytes), offsets in decimal:\n", title, b.size());
    s += line;
    if (b.empty()) return s + "  (no reply)\n";
    for (size_t i = 0; i < b.size(); i += 16) {
        snprintf(line, sizeof line, "%4zu:", i);
        s += line;
        for (size_t k = i; k < i + 16 && k < b.size(); k++) {
            snprintf(line, sizeof line, " %02X", b[k]);
            s += line;
        }
        s += '\n';
    }
    return s;
}

// ---------------------------------------------------------------- estimates

void smoothBatteryPower(Snapshot& s, double prevAvg) {
    if (!s.batP) { s.batPAvg = 0; return; }
    double p = *s.batP;
    s.batPAvg = prevAvg * p > 0 ? 0.5 * prevAvg + 0.5 * p : p;
}

std::optional<Eta> batteryEta(const Snapshot& s) {
    BatState st = batState(s);
    if (st != BatState::Charging && st != BatState::Discharging) return std::nullopt;
    if (!s.ratedWh || *s.ratedWh <= 0) return std::nullopt;
    double rated = *s.ratedWh;
    double stored;
    if (s.remainWh) stored = *s.remainWh;
    else if (s.soc) stored = rated * *s.soc / 100.0;
    else return std::nullopt;
    double p = std::fabs(s.batPAvg);
    if (p < 15) return std::nullopt;
    bool charging = st == BatState::Charging;
    double wh = charging ? rated - stored : stored - rated * kReservePct / 100.0;
    return Eta{charging, std::max(wh, 0.0) / p};
}

std::string etaLabel(const Eta& e) {
    char b[32];
    if (e.charging) return "Full in";
    snprintf(b, sizeof b, "Down to %.0f%% in", kReservePct);
    return b;
}

std::string etaText(const Eta& e) {
    if (e.hours <= 0) return e.charging ? "full" : "at reserve";
    if (e.hours > 48) return "more than 2 days";
    int mins = std::max(1, int(std::lround(e.hours * 60)));
    char dur[32];
    if (mins < 60) snprintf(dur, sizeof dur, "%d min", mins);
    else snprintf(dur, sizeof dur, "%d h %02d min", mins / 60, mins % 60);
    if (e.hours > 24) return dur;
    time_t now = time(nullptr), at = now + mins * 60;
    tm a{}, n{};
    localtime_r(&at, &a);
    localtime_r(&now, &n);
    char clock[16];
    strftime(clock, sizeof clock, "%H:%M", &a);
    return std::string(dur) + " (" + (a.tm_yday != n.tm_yday ? "tomorrow " : "") + clock + ")";
}

// ---------------------------------------------------------------- Bluetooth decode

namespace {
enum class Family { Unknown, Venus, Venus3, Venus3Pv, Mini };

Family family(const std::string& n) {
    if (n.find("VNSEM") != std::string::npos) return Family::Mini;
    if (n.find("VNSA") != std::string::npos || n.find("VNSD") != std::string::npos) return Family::Venus3Pv;
    if (n.find("VNSE3") != std::string::npos) return Family::Venus3;
    if (n.find("ACCP") != std::string::npos) return Family::Venus;
    return Family::Unknown;
}

int u16(const std::vector<uint8_t>& p, size_t o) { return o + 1 < p.size() ? p[o] | (p[o + 1] << 8) : 0; }
int i16(const std::vector<uint8_t>& p, size_t o) { return int16_t(uint16_t(u16(p, o))); }
}  // namespace

std::string bleFamilyLabel(const std::string& name) {
    switch (family(name)) {
        case Family::Venus: return "Venus C/E";
        case Family::Venus3: return "Venus E 3.0";
        case Family::Venus3Pv: return name.find("VNSA") != std::string::npos ? "Venus A" : "Venus D";
        case Family::Mini: return "Venus E Mini";
        default: return name;
    }
}

bool bleSupported(const std::string& name) {
    Family f = family(name);
    return f != Family::Mini && f != Family::Unknown;
}

void bleDecode(Snapshot& s, const std::string& name, const std::vector<uint8_t>* status,
               const std::vector<uint8_t>* bms) {
    Family fam = family(name);
    if (status && status->size() >= 14) {
        const auto& p = *status;
        s.ongrid = -double(i16(p, 2));            // device: + = feeding the house
        s.offgrid = std::fabs(double(i16(p, 0))); // backup socket
        s.remainWh = u16(p, 9) * 10.0;
        s.soc = double(p[11]);
        s.fw = u16(p, 12);
        size_t bo = 112 + (fam == Family::Venus3Pv ? 28 : 0);
        if (fam != Family::Venus && p.size() >= bo + 2) s.batP = double(i16(p, bo));   // - = discharging
    }
    if (bms && bms->size() >= 48) {
        const auto& p = *bms;
        double rated = u16(p, 12);
        if (rated >= 300) s.ratedWh = rated;
        double volts = u16(p, 14) / 100.0, amps = i16(p, 16) / 10.0;
        if (!s.batP && volts > 0) s.batP = volts * amps;
        if (!s.soc) s.soc = double(u16(p, 8));
        double tmax = -1e9;
        for (int k = 0; k < 4; k++) {
            double t = i16(p, 40 + 2 * k);
            if (fam != Family::Venus) t /= 10.0;   // Venus C/E reports whole degrees
            if (t != 0 && t > -30 && t < 90) tmax = std::max(tmax, t);
        }
        if (tmax > -1e9) s.temp = tmax;
    }
    if (s.soc && (*s.soc < 0 || *s.soc > 100)) s.soc = std::nullopt;
}

// ---------------------------------------------------------------- one poll

Snapshot pollOnce(const Settings& st, const Snapshot& prev) {
    if (!st.hasDevice()) {
        Snapshot s = prev;
        s.online = false;
        s.error = "No station chosen. Press s to search.";
        return s;
    }
    try {
        Snapshot r = st.link == Link::Ble ? blePoll(st, prev) : wifiPoll(st, prev);
        if (st.flip) {
            if (r.ongrid) r.ongrid = -*r.ongrid;
            if (r.batP) r.batP = -*r.batP;
        }
        smoothBatteryPower(r, prev.batPAvg);
        r.online = r.everOnline = true;
        r.error.clear();
        r.updated = nowEpochMs();
        return r;
    } catch (const std::exception& e) {
        Snapshot s = prev;
        s.online = false;
        s.error = e.what();
        return s;
    }
}
