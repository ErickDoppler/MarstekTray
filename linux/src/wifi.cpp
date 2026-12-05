// Marstek Device Local API (Rev 3.1.2): JSON-RPC over UDP on the LAN, port
// 30000 by default. Polled at most once a minute (faster polling is reported
// to make some stations unstable).
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <ifaddrs.h>
#include <map>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <set>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "../../src/json.h"
#include "model.h"

namespace {

int nextId = 0;

long long ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
void sleepMs(int t) { std::this_thread::sleep_for(std::chrono::milliseconds(t)); }

struct Sock {
    int fd = -1;
    explicit Sock(int port) {
        fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (fd < 0) throw std::runtime_error("UDP socket failed");
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
        // Bind the device port when free (as the HA integration does), else any port.
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(uint16_t(port));
        if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
            a.sin_port = 0;
            bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
        }
    }
    ~Sock() { if (fd >= 0) close(fd); }
    void send(in_addr dst, int port, const std::string& data) {
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(uint16_t(port));
        a.sin_addr = dst;
        sendto(fd, data.data(), data.size(), 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
    }
    // Waits up to timeoutMs for a datagram.
    bool recv(std::string& data, in_addr& from, int timeoutMs) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, timeoutMs) <= 0) return false;
        char buf[8192];
        sockaddr_in a{};
        socklen_t al = sizeof a;
        ssize_t n = recvfrom(fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&a), &al);
        if (n <= 0) return false;
        data.assign(buf, size_t(n));
        from = a.sin_addr;
        return true;
    }
};

Json rpc(Sock& s, in_addr dst, int port, const std::string& method, const std::string& params,
         int timeoutMs = 4000, int attempts = 2) {
    for (int k = 0; k < attempts; k++) {
        nextId = nextId % 999999 + 1;
        int id = nextId;
        s.send(dst, port, "{\"id\":" + std::to_string(id) + ",\"method\":\"" + method + "\",\"params\":" + params + "}");
        long long end = ms() + timeoutMs;
        while (ms() < end) {
            std::string data;
            in_addr from{};
            if (!s.recv(data, from, int(end - ms()))) break;
            if (from.s_addr != dst.s_addr) continue;
            Json j;
            if (!JsonParser::parse(data, j)) continue;
            double rid = -1;
            if (!j.num("id", rid) || int(rid) != id) continue;
            if (const Json* e = j.get("error")) {
                double code = 0;
                e->num("code", code);
                throw std::runtime_error(method + " error " + std::to_string(int(code)) + ": " + e->str("message"));
            }
            if (const Json* r = j.get("result"); r && r->t == Json::Obj) return *r;
        }
        sleepMs(300);
    }
    throw std::runtime_error(method + ": no reply");
}

OptD num(const Json& o, const char* k) {
    double v;
    if (o.num(k, v)) return v;
    return std::nullopt;
}

bool isHw3(const std::string& d) { return d.find("3.0") != std::string::npos || d.find(" 3") != std::string::npos; }

}  // namespace

Snapshot wifiPoll(const Settings& st, const Snapshot& prev) {
    Snapshot s = prev;
    s.clearLive();
    s.raw03.clear();
    s.raw14.clear();
    in_addr dst{};
    if (inet_pton(AF_INET, st.ip.c_str(), &dst) != 1) throw std::runtime_error("Invalid IP address: " + st.ip);
    int cycle = prev.cycle;
    s.cycle = cycle + 1;
    bool anyOk = false;
    std::string lastErr;
    Sock sock(st.port);
    auto call = [&](const char* m, const char* p, Json& out) {
        try { out = rpc(sock, dst, st.port, m, p); anyOk = true; return true; }
        catch (const std::exception& e) { lastErr = e.what(); return false; }
    };
    Json r;
    if (s.device.empty() || cycle % 10 == 0) {
        if (call("Marstek.GetDevice", "{\"ble_mac\":\"0\"}", r)) {
            s.device = r.str("device");
            if (auto v = num(r, "ver")) s.fw = int(*v);
        }
        sleepMs(1000);
    }
    bool esOk = call("ES.GetStatus", "{\"id\":0}", r);
    if (esOk) {
        s.ongrid = num(r, "ongrid_power"); s.offgrid = num(r, "offgrid_power"); s.batP = num(r, "bat_power");
        s.pv = num(r, "pv_power"); s.soc = num(r, "bat_soc");
        if (auto c = num(r, "bat_cap"); c && *c > 0) s.ratedWh = c;
    }
    sleepMs(1000);
    if (call("Bat.GetStatus", "{\"id\":0}", r)) {
        if (auto v = num(r, "soc")) s.soc = v;
        s.temp = num(r, "bat_temp");
        if (auto c = num(r, "rated_capacity"); c && *c > 0) s.ratedWh = c;
    }
    // ES.GetMode also carries grid power and SOC: fallback for firmware where
    // ES.GetStatus does not answer (reported on Venus E v137/v139).
    if (!esOk || cycle % 5 == 0 || s.mode.empty()) {
        sleepMs(1000);
        if (call("ES.GetMode", "{\"id\":0}", r)) {
            s.mode = r.str("mode");
            if (!s.ongrid) s.ongrid = num(r, "ongrid_power");
            if (!s.offgrid) s.offgrid = num(r, "offgrid_power");
            if (!s.soc) s.soc = num(r, "bat_soc");
            if (auto ct = num(r, "ct_state"); ct && *ct == 1) s.ctTotal = num(r, "total_power");
        }
    }
    if (!anyOk) throw std::runtime_error(lastErr);

    // Scaling quirks from ha-marstek-local-api: hardware v2 firmware < 154 reports 0.1 W.
    if (s.batP) {
        double v = *s.batP;
        if (!isHw3(s.device) && s.fw >= 1 && s.fw <= 153) v /= 10.0;
        if (std::fabs(v) > 5000) v /= 10.0;
        s.batP = v;
    }
    if (s.temp) { double t = *s.temp; while (t > 90) t /= 10.0; s.temp = t; }
    if (s.ratedWh && (*s.ratedWh < 300 || *s.ratedWh > 100000)) s.ratedWh = std::nullopt;
    return s;
}

std::vector<Found> wifiDiscover(int port) {
    std::set<in_addr_t> targets{htonl(INADDR_BROADCAST)};
    ifaddrs* ifs = nullptr;
    if (getifaddrs(&ifs) == 0) {
        for (ifaddrs* i = ifs; i; i = i->ifa_next)
            if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && (i->ifa_flags & IFF_BROADCAST) && i->ifa_broadaddr)
                targets.insert(reinterpret_cast<sockaddr_in*>(i->ifa_broadaddr)->sin_addr.s_addr);
        freeifaddrs(ifs);
    }
    std::map<std::string, Found> found;
    Sock sock(port);
    const std::string req = "{\"id\":0,\"method\":\"Marstek.GetDevice\",\"params\":{\"ble_mac\":\"0\"}}";
    for (int round = 0; round < 3; round++) {
        for (auto t : targets) { in_addr a{}; a.s_addr = t; sock.send(a, port, req); }
        long long end = ms() + 2000;
        while (ms() < end) {
            std::string data;
            in_addr from{};
            if (!sock.recv(data, from, int(end - ms()))) break;
            Json j;
            if (!JsonParser::parse(data, j)) continue;
            const Json* r = j.get("result");
            double id = -1;
            if (!r || !j.num("id", id) || id != 0 || !r->get("ble_mac")) continue;
            char ip[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &from, ip, sizeof ip);
            Found f;
            f.address = ip;
            f.name = r->str("device");
            if (auto v = num(*r, "ver")) f.fw = int(*v);
            found[ip] = f;
        }
    }
    std::vector<Found> v;
    for (auto& kv : found) v.push_back(kv.second);
    return v;
}
