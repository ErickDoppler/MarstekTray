// Bluetooth LE link to Marstek devices (WinRT, no pairing needed).
//
// Frame format (reverse-engineered; see tomquist/hmjs docs/bluetooth-protocol.md
// and rweijnen/marstek-venus-monitor): 0x73, total length, 0x23, command,
// payload, XOR of all previous bytes. Service 0xFF00, write 0xFF01, notify 0xFF02.
// Only read-only queries are sent by this app.
#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

struct BleDeviceInfo {
    uint64_t addr = 0;
    std::string name;
    int rssi = 0;
};

// All functions must run on a thread that called RoInitialize(RO_INIT_MULTITHREADED).

// Scans for `ms` milliseconds and returns advertising devices named MST_* / MARS_*.
bool bleScan(DWORD ms, std::vector<BleDeviceInfo>& out, HANDLE quitEvt, std::string& err);

std::string bleAddrToString(uint64_t addr);
bool bleAddrFromString(const std::string& s, uint64_t& addr);

class BleSession {
public:
    BleSession();
    ~BleSession();
    BleSession(const BleSession&) = delete;
    BleSession& operator=(const BleSession&) = delete;

    bool connect(uint64_t addr, HANDLE quitEvt, std::string& err);
    // Sends one command and waits for the reply with the same command byte.
    // `payload` receives the reply payload (frame minus header and checksum).
    bool query(uint8_t cmd, std::vector<uint8_t>& payload, DWORD timeoutMs, std::string& err);
    void close();

private:
    struct Impl;
    Impl* p_;
};
