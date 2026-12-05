// Bluetooth LE link through BlueZ (org.bluez on the system D-Bus).
// Frame: 0x73, total length, 0x23, command, payload, XOR of all previous bytes.
// Service FF00: write FF01 (without response), notify FF02. Read-only commands
// only: 0x03 status, 0x14 battery. Connect, query, disconnect on every poll so
// the phone app can still get in between.
#include <chrono>
#include <map>
#include <stdexcept>
#include <thread>

#include "dbus.h"
#include "model.h"

namespace {

const char* BLUEZ = "org.bluez";
const char* UUID_TX = "0000ff01-0000-1000-8000-00805f9b34fb";
const char* UUID_RX = "0000ff02-0000-1000-8000-00805f9b34fb";

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
long long ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Bus {
    DBus d;
    Bus() {
        std::string err;
        if (!d.open(err)) throw std::runtime_error(err);
    }
    DMsg call(const std::string& path, const std::string& iface, const std::string& member,
              const std::string& sig = "", const DWriter& body = DWriter(), int timeoutMs = 10000) {
        DMsg r;
        std::string err;
        if (!d.call(BLUEZ, path, iface, member, sig, body, r, timeoutMs, err)) throw std::runtime_error(err);
        return r;
    }
    bool tryCall(const std::string& path, const std::string& iface, const std::string& member,
                 std::string& err, int timeoutMs = 10000) {
        DMsg r;
        return d.call(BLUEZ, path, iface, member, "", DWriter(), r, timeoutMs, err);
    }
    // a{oa{sa{sv}}}
    DVal objects() {
        DMsg r = call("/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects");
        return r.args.empty() ? DVal() : r.args[0];
    }
    DVal prop(const std::string& path, const std::string& iface, const std::string& name) {
        DWriter w;
        w.str(iface);
        w.str(name);
        DMsg r;
        std::string err;
        if (!d.call(BLUEZ, path, "org.freedesktop.DBus.Properties", "Get", "ss", w, r, 5000, err) || r.args.empty())
            return DVal();
        return r.args[0].val();
    }
};

std::string findAdapter(const DVal& objs) {
    std::string first;
    for (auto& e : objs.items) {
        if (e.items.size() != 2) continue;
        if (const DVal* a = e.items[1].at("org.bluez.Adapter1")) {
            if (first.empty()) first = e.items[0].s;
            const DVal* p = a->at("Powered");
            if (p && p->val().u) return e.items[0].s;
        }
    }
    if (first.empty()) throw std::runtime_error("No Bluetooth adapter found (is bluetoothd running?)");
    throw std::runtime_error("Bluetooth is off. Turn it on, e.g. `bluetoothctl power on`.");
}

std::string devicePath(const std::string& adapter, std::string addr) {
    for (auto& c : addr) c = c == ':' ? '_' : char(toupper(c));
    return adapter + "/dev_" + addr;
}

const DVal* ifaceOf(const DVal& objs, const std::string& path, const char* iface) {
    for (auto& e : objs.items)
        if (e.items.size() == 2 && e.items[0].s == path) return e.items[1].at(iface);
    return nullptr;
}

void setLeFilter(Bus& b, const std::string& adapter) {
    DWriter w;
    size_t a = w.arrayBegin(8);
    w.structBegin();
    w.str("Transport");
    w.variantStr("le");
    w.arrayEnd(a, 8);
    try { b.call(adapter, "org.bluez.Adapter1", "SetDiscoveryFilter", "a{sv}", w); } catch (...) {}
}

bool startDiscovery(Bus& b, const std::string& adapter) {
    setLeFilter(b, adapter);
    std::string err;
    if (b.tryCall(adapter, "org.bluez.Adapter1", "StartDiscovery", err)) return true;
    return err.find("InProgress") != std::string::npos;   // someone else is scanning: fine
}

void stopDiscovery(Bus& b, const std::string& adapter) {
    std::string err;
    b.tryCall(adapter, "org.bluez.Adapter1", "StopDiscovery", err);
}

std::vector<uint8_t> frame(uint8_t cmd) {
    std::vector<uint8_t> f{0x73, 5, 0x23, cmd, 0};
    f[4] = f[0] ^ f[1] ^ f[2] ^ f[3];
    return f;
}

// Pulls one complete frame for cmd out of buf; returns true and its payload.
bool extractFrame(std::vector<uint8_t>& buf, uint8_t cmd, std::vector<uint8_t>& payload) {
    for (;;) {
        size_t i = 0;
        while (i < buf.size() && buf[i] != 0x73) i++;
        buf.erase(buf.begin(), buf.begin() + long(i));
        if (buf.size() < 2) return false;
        size_t len = buf[1];
        if (len < 5) { buf.erase(buf.begin()); continue; }
        if (buf.size() < len) return false;
        std::vector<uint8_t> f(buf.begin(), buf.begin() + long(len));
        buf.erase(buf.begin(), buf.begin() + long(len));
        if (f[2] != 0x23 || f[3] != cmd) continue;
        payload.assign(f.begin() + 4, f.end() - 1);
        return true;
    }
}

std::string friendly(const std::string& e) {
    if (e.find("AccessDenied") != std::string::npos || e.find("NotPermitted") != std::string::npos)
        return e + " (add your user to the 'bluetooth' group?)";
    if (e.find("abort") != std::string::npos || e.find("Timeout") != std::string::npos ||
        e.find("timed out") != std::string::npos || e.find("Failed") != std::string::npos)
        return "Could not connect: " + e + ". Is the station in range, and the Marstek app on your phone closed?";
    return e;
}

std::map<uint8_t, std::vector<uint8_t>> query(const std::string& addr, const std::vector<uint8_t>& cmds) {
    Bus b;
    DVal objs = b.objects();
    std::string adapter = findAdapter(objs);
    std::string dev = devicePath(adapter, addr);

    // BlueZ forgets unpaired devices after a while: find it again if needed.
    if (!ifaceOf(objs, dev, "org.bluez.Device1")) {
        bool started = startDiscovery(b, adapter);
        long long end = ms() + 15000;
        while (ms() < end) {
            sleepMs(500);
            objs = b.objects();
            if (ifaceOf(objs, dev, "org.bluez.Device1")) break;
        }
        if (started) stopDiscovery(b, adapter);
        if (!ifaceOf(objs, dev, "org.bluez.Device1"))
            throw std::runtime_error("Station " + addr + " not found. Is it in range?");
    }

    struct Guard {
        Bus& b; std::string dev, rx; bool notifying = false;
        ~Guard() {
            std::string err;
            if (notifying) b.tryCall(rx, "org.bluez.GattCharacteristic1", "StopNotify", err, 3000);
            b.tryCall(dev, "org.bluez.Device1", "Disconnect", err, 5000);
        }
    } guard{b, dev, std::string()};

    std::string err;
    bool ok = false;
    for (int attempt = 0; attempt < 2 && !ok; attempt++) {
        if (attempt) sleepMs(1500);
        ok = b.tryCall(dev, "org.bluez.Device1", "Connect", err, 30000) ||
             err.find("AlreadyConnected") != std::string::npos;
    }
    if (!ok) throw std::runtime_error(friendly(err));

    long long end = ms() + 15000;
    while (!b.prop(dev, "org.bluez.Device1", "ServicesResolved").u) {
        if (ms() > end) throw std::runtime_error("Connected, but the station's services did not show up");
        sleepMs(200);
    }

    objs = b.objects();
    std::string tx, rx;
    for (auto& e : objs.items) {
        if (e.items.size() != 2 || e.items[0].s.compare(0, dev.size() + 1, dev + "/") != 0) continue;
        const DVal* c = e.items[1].at("org.bluez.GattCharacteristic1");
        if (!c) continue;
        const DVal* u = c->at("UUID");
        if (!u) continue;
        if (u->val().s == UUID_TX) tx = e.items[0].s;
        if (u->val().s == UUID_RX) rx = e.items[0].s;
    }
    if (tx.empty() || rx.empty()) throw std::runtime_error("This device does not offer the Marstek service (FF00)");
    guard.rx = rx;

    if (!b.d.addMatch("type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
                      "member='PropertiesChanged',path='" + rx + "'", err))
        throw std::runtime_error(err);
    b.call(rx, "org.bluez.GattCharacteristic1", "StartNotify");
    guard.notifying = true;
    sleepMs(200);

    std::map<uint8_t, std::vector<uint8_t>> out;
    std::vector<uint8_t> buf;
    for (uint8_t cmd : cmds) {
        buf.clear();
        DWriter w;
        w.bytesArray(frame(cmd));
        size_t a = w.arrayBegin(8);
        w.structBegin();
        w.str("type");
        w.variantStr("command");   // write without response
        w.arrayEnd(a, 8);
        b.call(tx, "org.bluez.GattCharacteristic1", "WriteValue", "aya{sv}", w);

        long long until = ms() + 4000;
        std::vector<uint8_t> payload;
        while (ms() < until) {
            DMsg sig;
            if (!b.d.nextSignal(sig, int(until - ms()))) break;
            if (sig.path != rx || sig.member != "PropertiesChanged" || sig.args.size() < 2) continue;
            const DVal* v = sig.args[1].at("Value");
            if (!v) continue;
            auto bytes = v->bytes();
            buf.insert(buf.end(), bytes.begin(), bytes.end());
            if (extractFrame(buf, cmd, payload)) { out[cmd] = payload; break; }
        }
        sleepMs(300);
    }
    return out;
}

}  // namespace

std::vector<Found> bleScan(int scanMs) {
    Bus b;
    DVal objs = b.objects();
    std::string adapter = findAdapter(objs);
    bool started = startDiscovery(b, adapter);
    std::map<std::string, Found> found;
    long long end = ms() + scanMs;
    do {
        sleepMs(700);
        objs = b.objects();
        for (auto& e : objs.items) {
            if (e.items.size() != 2) continue;
            const DVal* d = e.items[1].at("org.bluez.Device1");
            if (!d) continue;
            const DVal* name = d->at("Name");
            const DVal* addr = d->at("Address");
            const DVal* rssi = d->at("RSSI");
            const DVal* conn = d->at("Connected");
            if (!name || !addr) continue;
            const std::string& n = name->val().s;
            if (n.rfind("MST_", 0) != 0 && n.rfind("MARS_", 0) != 0) continue;
            if (!rssi && !(conn && conn->val().u)) continue;   // cached but not seen now
            Found f;
            f.ble = true;
            f.address = addr->val().s;
            f.name = n;
            f.rssi = rssi ? int(rssi->val().i) : 0;
            found[f.address] = f;
        }
    } while (ms() < end);
    if (started) stopDiscovery(b, adapter);
    std::vector<Found> v;
    for (auto& kv : found) v.push_back(kv.second);
    return v;
}

Snapshot blePoll(const Settings& st, const Snapshot& prev) {
    Snapshot s = prev;
    s.clearLive();
    s.device = bleFamilyLabel(st.bleName);
    s.mode.clear();
    if (!bleSupported(st.bleName))
        throw std::runtime_error("Bluetooth data for " + st.bleName + " is not supported yet. Use Wi-Fi.");
    auto replies = query(st.bleAddr, {0x03, 0x14});
    auto it3 = replies.find(0x03), it14 = replies.find(0x14);
    s.raw03 = it3 != replies.end() ? it3->second : std::vector<uint8_t>();
    s.raw14 = it14 != replies.end() ? it14->second : std::vector<uint8_t>();
    if (s.raw03.empty() && s.raw14.empty()) throw std::runtime_error("Connected, but the station did not answer");
    bleDecode(s, st.bleName, s.raw03.empty() ? nullptr : &s.raw03, s.raw14.empty() ? nullptr : &s.raw14);
    return s;
}
