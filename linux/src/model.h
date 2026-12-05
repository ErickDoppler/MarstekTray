// Shared data model for the Linux terminal monitor: settings, one reading of
// the station, decoders and time estimates. Same rules as the Windows and
// Android apps (see the README for the sources of the offsets).
#pragma once
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

enum class Link { Wifi, Ble };

struct Settings {
    Link link = Link::Ble;
    std::string ip;
    int port = 30000;
    std::string bleAddr;     // AA:BB:CC:DD:EE:FF
    std::string bleName;     // MST_VNSE3_68ab
    int intervalSec = 60;
    bool flip = false;

    bool hasDevice() const { return link == Link::Ble ? !bleAddr.empty() : !ip.empty(); }
    static std::string path();
    bool load();
    bool save() const;
};

using OptD = std::optional<double>;

struct Snapshot {
    bool online = false, everOnline = false;
    std::string error, device;
    int fw = 0, cycle = 0;
    OptD soc, ongrid /* + = drawn from the power line */, offgrid /* backup socket */,
         batP /* + = charging */, pv, temp, ratedWh, remainWh, ctTotal;
    std::string mode;
    double batPAvg = 0;
    long long updated = 0;     // epoch ms of the last good reading
    std::vector<uint8_t> raw03, raw14;

    void clearLive() { soc = ongrid = offgrid = batP = pv = temp = remainWh = ctTotal = std::nullopt; }
};

struct Found {
    bool ble = false;
    std::string address, name;
    int rssi = 0, fw = 0;
};

enum class BatState { Unknown, Charging, Discharging, Idle };

inline BatState batState(const Snapshot& s) {
    if (!s.batP) return BatState::Unknown;
    if (*s.batP > 15) return BatState::Charging;
    if (*s.batP < -15) return BatState::Discharging;
    return BatState::Idle;
}
inline double gridIn(const Snapshot& s) { return s.ongrid && *s.ongrid > 0 ? *s.ongrid : 0; }
inline double toHouse(const Snapshot& s) { return s.ongrid && *s.ongrid < 0 ? -*s.ongrid : 0; }
inline double powerOut(const Snapshot& s) { return toHouse(s) + (s.offgrid ? std::max(*s.offgrid, 0.0) : 0); }
inline bool hasPowerOut(const Snapshot& s) { return s.everOnline && (s.ongrid || s.offgrid); }

std::string fmtW(double w);
std::string clockText(long long epochMs);
long long nowEpochMs();

// Time estimates: linear, from the smoothed battery power.
constexpr double kReservePct = 12.0;
struct Eta { bool charging; double hours; };
std::optional<Eta> batteryEta(const Snapshot& s);
std::string etaLabel(const Eta& e);
std::string etaText(const Eta& e);
void smoothBatteryPower(Snapshot& s, double prevAvg);

// Bluetooth: decodes the 0x03 / 0x14 reply payloads into s. Throws std::runtime_error.
std::string bleFamilyLabel(const std::string& name);
bool bleSupported(const std::string& name);
void bleDecode(Snapshot& s, const std::string& name, const std::vector<uint8_t>* status,
               const std::vector<uint8_t>* bms);

// Transports (ble.cpp / wifi.cpp). Both throw std::runtime_error with a readable message.
Snapshot blePoll(const Settings& st, const Snapshot& prev);
std::vector<Found> bleScan(int ms);
Snapshot wifiPoll(const Settings& st, const Snapshot& prev);
std::vector<Found> wifiDiscover(int port);

// One read over the chosen link; never throws. Keeps the last values (marked offline) on failure.
Snapshot pollOnce(const Settings& st, const Snapshot& prev);
std::string hexDump(const char* title, const std::vector<uint8_t>& b);
