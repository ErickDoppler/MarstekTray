// Minimal D-Bus client: just enough of the wire protocol to talk to BlueZ on
// the system bus, so the program needs no libraries (no GLib, no libdbus).
// Spec: https://dbus.freedesktop.org/doc/dbus-specification.html
#pragma once
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

// ---------------------------------------------------------------- values

// A decoded D-Bus value. Containers keep their items in `items`:
// array -> elements; struct / dict entry -> fields; variant -> one item.
struct DVal {
    char type = 0;          // signature code of this value ('y','b','s','a','(', '{', 'v', ...)
    std::string sig;        // full signature of this value (for variants: the inner one)
    uint64_t u = 0;         // y b q u t, and n i x as two's complement
    int64_t i = 0;          // n i x
    double d = 0;
    std::string s;          // s o g
    std::vector<DVal> items;

    bool isNull() const { return type == 0; }
    // For a{sv} / a{s...} / a{o...}: the value of the entry whose key is `key`.
    const DVal* at(const std::string& key) const {
        for (auto& e : items)
            if (e.items.size() == 2 && e.items[0].s == key) return &e.items[1];
        return nullptr;
    }
    // Unwraps variants.
    const DVal& val() const { return type == 'v' && !items.empty() ? items[0].val() : *this; }
    std::vector<uint8_t> bytes() const {
        std::vector<uint8_t> b;
        for (auto& e : val().items) b.push_back(uint8_t(e.u));
        return b;
    }
};

// ---------------------------------------------------------------- writer

class DWriter {
public:
    std::vector<uint8_t> b;

    void pad(size_t n) { while (b.size() % n) b.push_back(0); }
    void y(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) { pad(4); for (int k = 0; k < 4; k++) b.push_back(uint8_t(v >> (8 * k))); }
    void bo(bool v) { u32(v ? 1 : 0); }
    void str(const std::string& s) { u32(uint32_t(s.size())); b.insert(b.end(), s.begin(), s.end()); b.push_back(0); }
    void obj(const std::string& s) { str(s); }
    void sig(const std::string& s) { y(uint8_t(s.size())); b.insert(b.end(), s.begin(), s.end()); b.push_back(0); }
    // Arrays: call begin with the element alignment, write elements, then end.
    size_t arrayBegin(size_t elemAlign) {
        u32(0);
        size_t lenPos = b.size() - 4;
        pad(elemAlign);
        return lenPos;
    }
    void arrayEnd(size_t lenPos, size_t elemAlign) {
        size_t start = lenPos + 4;
        while (start % elemAlign) start++;
        uint32_t len = uint32_t(b.size() - start);
        for (int k = 0; k < 4; k++) b[lenPos + k] = uint8_t(len >> (8 * k));
    }
    void structBegin() { pad(8); }
    void variantStr(const std::string& s) { sig("s"); str(s); }
    void bytesArray(const std::vector<uint8_t>& v) {
        u32(uint32_t(v.size()));
        b.insert(b.end(), v.begin(), v.end());
    }
};

// ---------------------------------------------------------------- message

struct DMsg {
    uint8_t type = 0;            // 1 call, 2 return, 3 error, 4 signal
    uint32_t serial = 0, replySerial = 0;
    std::string path, iface, member, errorName, sender, destination, signature;
    std::vector<DVal> args;      // decoded body

    std::string errorText() const {
        std::string t = errorName;
        if (!args.empty() && args[0].type == 's') t += ": " + args[0].s;
        return t;
    }
};

// ---------------------------------------------------------------- connection

class DBus {
public:
    ~DBus() { close(); }

    // Connects to the system bus and says Hello.
    bool open(std::string& err);
    void close();
    bool isOpen() const { return fd_ >= 0; }

    // Calls a method and waits for its reply (or error) for up to timeoutMs.
    // `body` holds the marshalled arguments for signature `sig`.
    // Signals arriving meanwhile are queued for pollSignal().
    bool call(const std::string& dest, const std::string& path, const std::string& iface,
              const std::string& member, const std::string& sig, const DWriter& body,
              DMsg& reply, int timeoutMs, std::string& err);
    bool call(const std::string& dest, const std::string& path, const std::string& iface,
              const std::string& member, DMsg& reply, int timeoutMs, std::string& err) {
        return call(dest, path, iface, member, "", DWriter(), reply, timeoutMs, err);
    }

    // Returns the next queued or incoming signal, waiting up to timeoutMs.
    bool nextSignal(DMsg& sig, int timeoutMs);

    bool addMatch(const std::string& rule, std::string& err);

private:
    int fd_ = -1;
    uint32_t serial_ = 0;
    std::vector<uint8_t> in_;
    std::deque<DMsg> signals_;

    bool sendAll(const void* p, size_t n);
    bool readMsg(DMsg& m, int timeoutMs);   // false on timeout or error
    bool fill(size_t need, long deadlineMs);
};
