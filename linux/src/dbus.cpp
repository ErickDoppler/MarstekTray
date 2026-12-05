#include "dbus.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static long nowMs() {
    using namespace std::chrono;
    return long(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// ---------------------------------------------------------------- reader

namespace {

struct Reader {
    const uint8_t* p;
    size_t n, pos = 0;
    bool big = false, ok = true;

    void align(size_t a) { while (pos % a) pos++; if (pos > n) ok = false; }
    uint64_t raw(int bytes) {
        align(size_t(bytes));
        if (pos + bytes > n) { ok = false; return 0; }
        uint64_t v = 0;
        for (int k = 0; k < bytes; k++) {
            uint64_t byte = p[pos + k];
            v |= big ? byte << (8 * (bytes - 1 - k)) : byte << (8 * k);
        }
        pos += bytes;
        return v;
    }
    std::string str() {
        uint32_t len = uint32_t(raw(4));
        if (!ok || pos + len + 1 > n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + pos), len);
        pos += len + 1;
        return s;
    }
    std::string sig() {
        if (pos >= n) { ok = false; return {}; }
        uint8_t len = p[pos++];
        if (pos + len + 1 > n) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p + pos), len);
        pos += len + 1;
        return s;
    }
};

// Length of the single complete type starting at sig[i].
size_t typeLen(const std::string& sig, size_t i) {
    if (i >= sig.size()) return 0;
    char c = sig[i];
    if (c == 'a') return 1 + typeLen(sig, i + 1);
    if (c == '(' || c == '{') {
        char close = c == '(' ? ')' : '}';
        size_t j = i + 1;
        while (j < sig.size() && sig[j] != close) {
            size_t l = typeLen(sig, j);
            if (l == 0) return 0;
            j += l;
        }
        return j - i + 1;
    }
    return 1;
}

size_t alignOf(char c) {
    switch (c) {
        case 'y': case 'g': case 'v': return 1;
        case 'n': case 'q': return 2;
        case 'x': case 't': case 'd': case '(': case '{': return 8;
        default: return 4;   // b i u s o a h
    }
}


DVal readOne(Reader& r, const std::string& t, int depth) {
    DVal v;
    v.type = t[0];
    v.sig = t;
    if (depth > 32) { r.ok = false; return v; }
    switch (t[0]) {
        case 'y': v.u = r.raw(1); break;
        case 'b': v.u = r.raw(4) ? 1 : 0; break;
        case 'n': v.u = r.raw(2); v.i = int16_t(v.u); break;
        case 'q': v.u = r.raw(2); v.i = int64_t(v.u); break;
        case 'i': v.u = r.raw(4); v.i = int32_t(v.u); break;
        case 'u': case 'h': v.u = r.raw(4); v.i = int64_t(v.u); break;
        case 'x': v.u = r.raw(8); v.i = int64_t(v.u); break;
        case 't': v.u = r.raw(8); v.i = int64_t(v.u); break;
        case 'd': { uint64_t b = r.raw(8); memcpy(&v.d, &b, 8); break; }
        case 's': case 'o': v.s = r.str(); break;
        case 'g': v.s = r.sig(); break;
        case 'v': {
            std::string inner = r.sig();
            if (!r.ok || inner.empty()) { r.ok = false; break; }
            v.items.push_back(readOne(r, inner, depth + 1));
            break;
        }
        case 'a': {
            uint32_t len = uint32_t(r.raw(4));
            std::string elem = t.substr(1);
            r.align(alignOf(elem[0]));
            size_t end = r.pos + len;
            if (end > r.n) { r.ok = false; break; }
            while (r.ok && r.pos < end) v.items.push_back(readOne(r, elem, depth + 1));
            break;
        }
        case '(': case '{': {
            r.align(8);
            v.items = [&] {
                std::vector<DVal> fields;
                std::string inner = t.substr(1, t.size() - 2);
                size_t j = 0;
                while (r.ok && j < inner.size()) {
                    size_t l = typeLen(inner, j);
                    if (l == 0) { r.ok = false; break; }
                    fields.push_back(readOne(r, inner.substr(j, l), depth + 1));
                    j += l;
                }
                return fields;
            }();
            break;
        }
        default: r.ok = false;
    }
    return v;
}

}  // namespace

// ---------------------------------------------------------------- connection

bool DBus::sendAll(const void* p, size_t n) {
    auto c = static_cast<const uint8_t*>(p);
    while (n) {
        ssize_t w = ::send(fd_, c, n, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w;
        n -= size_t(w);
    }
    return true;
}

bool DBus::fill(size_t need, long deadline) {
    while (in_.size() < need) {
        long left = deadline - nowMs();
        if (left <= 0) return false;
        pollfd pfd{fd_, POLLIN, 0};
        int r = ::poll(&pfd, 1, int(left));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        uint8_t buf[8192];
        ssize_t got = ::recv(fd_, buf, sizeof buf, 0);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) { close(); return false; }
        in_.insert(in_.end(), buf, buf + got);
    }
    return true;
}

bool DBus::open(std::string& err) {
    close();
    const char* addr = "/run/dbus/system_bus_socket";
    if (const char* env = getenv("DBUS_SYSTEM_BUS_ADDRESS")) {
        const char* k = strstr(env, "unix:path=");
        if (k) addr = k + 10;   // simple form only
    }
    fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) { err = "socket failed"; return false; }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", addr);
    std::string a(addr);
    if (size_t comma = a.find(','); comma != std::string::npos) sa.sun_path[comma] = 0;
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&sa), sizeof sa) < 0) {
        err = std::string("cannot reach the system D-Bus (") + sa.sun_path + ")";
        close();
        return false;
    }
    // SASL EXTERNAL with our uid, hex-encoded as text.
    char uid[32];
    snprintf(uid, sizeof uid, "%u", unsigned(getuid()));
    std::string hex;
    for (char* c = uid; *c; c++) { char h[3]; snprintf(h, sizeof h, "%02x", unsigned(uint8_t(*c))); hex += h; }
    std::string auth = std::string(1, '\0') + "AUTH EXTERNAL " + hex + "\r\n";
    if (!sendAll(auth.data(), auth.size())) { err = "D-Bus auth send failed"; close(); return false; }
    long deadline = nowMs() + 3000;
    std::string line;
    while (line.find("\r\n") == std::string::npos) {
        if (!fill(in_.size() + 1, deadline)) { err = "D-Bus auth: no answer"; close(); return false; }
        line.assign(in_.begin(), in_.end());
    }
    if (line.compare(0, 2, "OK") != 0) { err = "D-Bus auth rejected"; close(); return false; }
    in_.erase(in_.begin(), in_.begin() + long(line.find("\r\n") + 2));
    const char* begin = "BEGIN\r\n";
    if (!sendAll(begin, strlen(begin))) { err = "D-Bus BEGIN failed"; close(); return false; }

    DMsg r;
    if (!call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello", r, 3000, err)) {
        close();
        return false;
    }
    return true;
}

void DBus::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    in_.clear();
    signals_.clear();
}

bool DBus::readMsg(DMsg& m, int timeoutMs) {
    if (fd_ < 0) return false;
    long deadline = nowMs() + timeoutMs;
    if (!fill(16, deadline)) return false;
    Reader h{in_.data(), in_.size()};
    h.big = in_[0] == 'B';
    h.pos = 4;
    uint32_t bodyLen = uint32_t(h.raw(4));
    h.raw(4);                       // serial
    uint32_t fieldsLen = uint32_t(h.raw(4));
    size_t headerEnd = 16 + fieldsLen;
    while (headerEnd % 8) headerEnd++;
    size_t total = headerEnd + bodyLen;
    if (total > (64u << 20)) { close(); return false; }
    if (!fill(total, deadline + 5000)) return false;

    Reader r{in_.data(), total};
    r.big = in_[0] == 'B';
    m = DMsg();
    m.type = in_[1];
    r.pos = 8;
    m.serial = uint32_t(r.raw(4));
    DVal fields = readOne(r, "a(yv)", 0);
    for (auto& f : fields.items) {
        if (f.items.size() != 2) continue;
        const DVal& v = f.items[1].val();
        switch (f.items[0].u) {
            case 1: m.path = v.s; break;
            case 2: m.iface = v.s; break;
            case 3: m.member = v.s; break;
            case 4: m.errorName = v.s; break;
            case 5: m.replySerial = uint32_t(v.u); break;
            case 6: m.destination = v.s; break;
            case 7: m.sender = v.s; break;
            case 8: m.signature = v.s; break;
        }
    }
    r.pos = headerEnd;
    size_t j = 0;
    while (r.ok && j < m.signature.size()) {
        size_t l = typeLen(m.signature, j);
        if (l == 0) break;
        m.args.push_back(readOne(r, m.signature.substr(j, l), 0));
        j += l;
    }
    in_.erase(in_.begin(), in_.begin() + long(total));
    return true;
}

bool DBus::call(const std::string& dest, const std::string& path, const std::string& iface,
                const std::string& member, const std::string& sig, const DWriter& body,
                DMsg& reply, int timeoutMs, std::string& err) {
    if (fd_ < 0) { err = "D-Bus not connected"; return false; }
    uint32_t serial = ++serial_;
    DWriter h;
    h.y('l'); h.y(1); h.y(0); h.y(1);
    h.u32(uint32_t(body.b.size()));
    h.u32(serial);
    size_t arr = h.arrayBegin(8);
    auto field = [&](uint8_t code, const char* t, const std::string& v) {
        h.structBegin();
        h.y(code);
        h.sig(t);
        if (t[0] == 'g') h.sig(v); else h.str(v);
    };
    field(1, "o", path);
    if (!iface.empty()) field(2, "s", iface);
    field(3, "s", member);
    field(6, "s", dest);
    if (!sig.empty()) field(8, "g", sig);
    h.arrayEnd(arr, 8);
    h.pad(8);
    h.b.insert(h.b.end(), body.b.begin(), body.b.end());
    if (!sendAll(h.b.data(), h.b.size())) { err = "D-Bus send failed"; close(); return false; }

    long deadline = nowMs() + timeoutMs;
    for (;;) {
        long left = deadline - nowMs();
        if (left <= 0) { err = member + ": timed out"; return false; }
        DMsg m;
        if (!readMsg(m, int(left))) {
            if (fd_ < 0) { err = "D-Bus connection lost"; return false; }
            continue;
        }
        if (m.type == 4) { signals_.push_back(std::move(m)); continue; }
        if (m.replySerial != serial) continue;
        if (m.type == 3) { err = m.errorText(); reply = std::move(m); return false; }
        reply = std::move(m);
        return true;
    }
}

bool DBus::nextSignal(DMsg& sig, int timeoutMs) {
    long deadline = nowMs() + timeoutMs;
    for (;;) {
        if (!signals_.empty()) { sig = std::move(signals_.front()); signals_.pop_front(); return true; }
        long left = deadline - nowMs();
        if (left <= 0 || fd_ < 0) return false;
        DMsg m;
        if (!readMsg(m, int(left))) continue;
        if (m.type == 4) signals_.push_back(std::move(m));
    }
}

bool DBus::addMatch(const std::string& rule, std::string& err) {
    DWriter w;
    w.str(rule);
    DMsg r;
    return call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "AddMatch", "s", w, r, 3000, err);
}
