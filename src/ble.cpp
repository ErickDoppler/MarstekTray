// WinRT Bluetooth LE transport, written against the raw ABI headers that ship
// with mingw-w64 (no C++/WinRT, no WRL Callback): async operations are polled
// and event delegates are small hand-written COM objects.

#include "ble.h"

// mingw-w64's windows.foundation.h specializes IReference<UINT8> and
// IReference<boolean>, which are the same type (boolean is unsigned char).
// Skip the second one; this file does not use it.
#define ____FIReference_1_boolean_INTERFACE_DEFINED__

#include <objidl.h>
#include <roapi.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <windows.devices.bluetooth.advertisement.h>
#include <windows.devices.bluetooth.genericattributeprofile.h>
#include <windows.devices.bluetooth.h>
#include <windows.foundation.collections.h>
#include <windows.foundation.h>
#include <windows.storage.streams.h>
#include <robuffer.h>

#include <atomic>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>

// mingw-w64 only forward-declares IBluetoothLEDevice3. IID and method order
// below were read from the Windows metadata (Windows.Devices.Bluetooth).
namespace ABI { namespace Windows { namespace Devices { namespace Bluetooth {
MIDL_INTERFACE("aee9e493-44ac-40dc-af33-b2c13c01ca46")
IBluetoothLEDevice3 : public IInspectable {
    virtual HRESULT STDMETHODCALLTYPE get_DeviceAccessInformation(IInspectable** value) = 0;
    virtual HRESULT STDMETHODCALLTYPE RequestAccessAsync(IInspectable** op) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesAsync(
        ABI::Windows::Foundation::IAsyncOperation<GenericAttributeProfile::GattDeviceServicesResult*>** op) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesWithCacheModeAsync(
        BluetoothCacheMode mode,
        ABI::Windows::Foundation::IAsyncOperation<GenericAttributeProfile::GattDeviceServicesResult*>** op) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesForUuidAsync(
        GUID uuid, ABI::Windows::Foundation::IAsyncOperation<GenericAttributeProfile::GattDeviceServicesResult*>** op) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGattServicesForUuidWithCacheModeAsync(
        GUID uuid, BluetoothCacheMode mode,
        ABI::Windows::Foundation::IAsyncOperation<GenericAttributeProfile::GattDeviceServicesResult*>** op) = 0;
};
}}}}
__CRT_UUID_DECL(ABI::Windows::Devices::Bluetooth::IBluetoothLEDevice3, 0xaee9e493, 0x44ac, 0x40dc, 0xaf, 0x33, 0xb2,
                0xc1, 0x3c, 0x01, 0xca, 0x46)

using namespace ABI::Windows::Foundation;
using namespace ABI::Windows::Foundation::Collections;
using namespace ABI::Windows::Devices::Bluetooth;
using namespace ABI::Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace ABI::Windows::Devices::Bluetooth::Advertisement;
using namespace ABI::Windows::Storage::Streams;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

static const GUID kService = {0x0000ff00, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
static const GUID kTxChar = {0x0000ff01, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
static const GUID kRxChar = {0x0000ff02, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};

static std::string hrText(const char* what, HRESULT hr) {
    char b[160];
    snprintf(b, sizeof b, "%s failed (0x%08lX)", what, (unsigned long)hr);
    return b;
}

// Polls an IAsyncOperation / IAsyncAction until it finishes.
template <class T>
static HRESULT awaitOp(T* op, DWORD timeoutMs, HANDLE quitEvt) {
    if (!op) return E_POINTER;
    ComPtr<IAsyncInfo> info;
    HRESULT hr = op->QueryInterface(__uuidof(IAsyncInfo), (void**)info.GetAddressOf());
    if (FAILED(hr)) return hr;
    DWORD start = GetTickCount();
    for (;;) {
        AsyncStatus st = AsyncStatus::Started;
        info->get_Status(&st);
        if (st == AsyncStatus::Completed) return S_OK;
        if (st == AsyncStatus::Error) {
            HRESULT e = E_FAIL;
            info->get_ErrorCode(&e);
            return FAILED(e) ? e : E_FAIL;
        }
        if (st == AsyncStatus::Canceled) return E_ABORT;
        if (GetTickCount() - start > timeoutMs) { info->Cancel(); return HRESULT_FROM_WIN32(ERROR_TIMEOUT); }
        if (quitEvt && WaitForSingleObject(quitEvt, 15) == WAIT_OBJECT_0) { info->Cancel(); return E_ABORT; }
        if (!quitEvt) Sleep(15);
    }
}

template <class I>
class Delegate : public I {
public:
    virtual ~Delegate() = default;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** pp) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(I) || riid == __uuidof(IAgileObject)) {
            *pp = static_cast<I*>(this);
            AddRef();
            return S_OK;
        }
        *pp = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = --ref_;
        if (!r) delete this;
        return r;
    }

private:
    std::atomic<ULONG> ref_{1};
};

static bool bufferBytes(IBuffer* b, std::vector<uint8_t>& out) {
    out.clear();
    if (!b) return false;
    UINT32 n = 0;
    b->get_Length(&n);
    ComPtr<::Windows::Storage::Streams::IBufferByteAccess> acc;
    if (FAILED(b->QueryInterface(__uuidof(::Windows::Storage::Streams::IBufferByteAccess), (void**)acc.GetAddressOf())))
        return false;
    byte* p = nullptr;
    if (FAILED(acc->Buffer(&p)) || !p) return false;
    out.assign(p, p + n);
    return true;
}

static HRESULT makeBuffer(const std::vector<uint8_t>& data, ComPtr<IBuffer>& out) {
    ComPtr<IInspectable> insp;
    HRESULT hr = RoActivateInstance(HStringReference(RuntimeClass_Windows_Storage_Streams_DataWriter).Get(), &insp);
    if (FAILED(hr)) return hr;
    ComPtr<IDataWriter> w;
    if (FAILED(hr = insp.As(&w))) return hr;
    if (FAILED(hr = w->WriteBytes(UINT32(data.size()), const_cast<BYTE*>(data.data())))) return hr;
    return w->DetachBuffer(out.ReleaseAndGetAddressOf());
}

static std::string hstringUtf8(HSTRING h) {
    UINT32 n = 0;
    const wchar_t* w = WindowsGetStringRawBuffer(h, &n);
    if (!w || !n) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w, int(n), nullptr, 0, nullptr, nullptr);
    std::string s(len, 0);
    WideCharToMultiByte(CP_UTF8, 0, w, int(n), &s[0], len, nullptr, nullptr);
    return s;
}

std::string bleAddrToString(uint64_t a) {
    char b[24];
    snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", unsigned(a >> 40) & 255, unsigned(a >> 32) & 255,
             unsigned(a >> 24) & 255, unsigned(a >> 16) & 255, unsigned(a >> 8) & 255, unsigned(a) & 255);
    return b;
}

bool bleAddrFromString(const std::string& s, uint64_t& addr) {
    uint64_t v = 0;
    int digits = 0;
    for (char c : s) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else if (c == ':' || c == '-') continue;
        else return false;
        v = (v << 4) | uint64_t(d);
        ++digits;
    }
    if (digits != 12) return false;
    addr = v;
    return true;
}

// ---------------------------------------------------------------- scanning
using AdvHandler = ITypedEventHandler<BluetoothLEAdvertisementWatcher*, BluetoothLEAdvertisementReceivedEventArgs*>;

struct ScanSink {
    std::mutex m;
    std::map<uint64_t, BleDeviceInfo> seen;
};

class OnAdvertisement : public Delegate<AdvHandler> {
public:
    explicit OnAdvertisement(std::shared_ptr<ScanSink> s) : s_(std::move(s)) {}
    HRESULT STDMETHODCALLTYPE Invoke(IBluetoothLEAdvertisementWatcher*, IBluetoothLEAdvertisementReceivedEventArgs* a) override {
        UINT64 addr = 0;
        INT16 rssi = 0;
        a->get_BluetoothAddress(&addr);
        a->get_RawSignalStrengthInDBm(&rssi);
        std::string name;
        ComPtr<IBluetoothLEAdvertisement> adv;
        if (SUCCEEDED(a->get_Advertisement(&adv)) && adv) {
            HSTRING h = nullptr;
            if (SUCCEEDED(adv->get_LocalName(&h)) && h) {
                name = hstringUtf8(h);
                WindowsDeleteString(h);
            }
        }
        std::lock_guard<std::mutex> l(s_->m);
        BleDeviceInfo& d = s_->seen[addr];
        d.addr = addr;
        d.rssi = rssi;
        if (!name.empty()) d.name = name;  // the name may come only in the scan response
        return S_OK;
    }

private:
    std::shared_ptr<ScanSink> s_;
};

bool bleScan(DWORD ms, std::vector<BleDeviceInfo>& out, HANDLE quitEvt, std::string& err) {
    out.clear();
    ComPtr<IInspectable> insp;
    HRESULT hr = RoActivateInstance(
        HStringReference(RuntimeClass_Windows_Devices_Bluetooth_Advertisement_BluetoothLEAdvertisementWatcher).Get(), &insp);
    if (FAILED(hr)) { err = hrText("Bluetooth scanner", hr); return false; }
    ComPtr<IBluetoothLEAdvertisementWatcher> w;
    if (FAILED(hr = insp.As(&w))) { err = hrText("Bluetooth scanner", hr); return false; }
    w->put_ScanningMode(BluetoothLEScanningMode_Active);

    auto sink = std::make_shared<ScanSink>();
    auto* handler = new OnAdvertisement(sink);
    EventRegistrationToken tok{};
    hr = w->add_Received(handler, &tok);
    handler->Release();
    if (FAILED(hr)) { err = hrText("Bluetooth scanner", hr); return false; }

    w->Start();
    DWORD start = GetTickCount();
    bool aborted = false;
    while (GetTickCount() - start < ms) {
        if (WaitForSingleObject(quitEvt, 100) == WAIT_OBJECT_0) break;
        BluetoothLEAdvertisementWatcherStatus st;
        if (SUCCEEDED(w->get_Status(&st)) && st == BluetoothLEAdvertisementWatcherStatus_Aborted) { aborted = true; break; }
    }
    w->Stop();
    w->remove_Received(tok);
    if (aborted) { err = "Bluetooth is off or this PC has no Bluetooth LE adapter"; return false; }

    std::lock_guard<std::mutex> l(sink->m);
    for (auto& kv : sink->seen) {
        const std::string& n = kv.second.name;
#ifdef BLE_SCAN_ALL  // test builds: list every advertiser
        out.push_back(kv.second);
        continue;
#endif
        if (n.rfind("MST", 0) == 0 || n.rfind("MARS", 0) == 0) out.push_back(kv.second);
    }
    return true;
}

// ---------------------------------------------------------------- session
using ValueHandler = ITypedEventHandler<GattCharacteristic*, GattValueChangedEventArgs*>;

struct RxSink {
    std::mutex m;
    std::vector<uint8_t> buf;
    HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~RxSink() { CloseHandle(evt); }
};

class OnValue : public Delegate<ValueHandler> {
public:
    explicit OnValue(std::shared_ptr<RxSink> s) : s_(std::move(s)) {}
    HRESULT STDMETHODCALLTYPE Invoke(IGattCharacteristic*, IGattValueChangedEventArgs* a) override {
        ComPtr<IBuffer> b;
        std::vector<uint8_t> bytes;
        if (SUCCEEDED(a->get_CharacteristicValue(&b)) && bufferBytes(b.Get(), bytes)) {
            std::lock_guard<std::mutex> l(s_->m);
            s_->buf.insert(s_->buf.end(), bytes.begin(), bytes.end());
            SetEvent(s_->evt);
        }
        return S_OK;
    }

private:
    std::shared_ptr<RxSink> s_;
};

struct BleSession::Impl {
    HANDLE quit = nullptr;
    ComPtr<IBluetoothLEDevice> dev;
    ComPtr<IGattDeviceService> svc;
    ComPtr<IGattCharacteristic> tx, rx;
    EventRegistrationToken tok{};
    bool subscribed = false;
    std::shared_ptr<RxSink> sink = std::make_shared<RxSink>();
};

BleSession::BleSession() : p_(new Impl) {}
BleSession::~BleSession() { close(); delete p_; }

static bool firstCharacteristic(IGattDeviceService3* s3, const GUID& uuid, HANDLE quit, ComPtr<IGattCharacteristic>& out,
                                std::string& err) {
    ComPtr<IAsyncOperation<GattCharacteristicsResult*>> op;
    HRESULT hr = s3->GetCharacteristicsForUuidAsync(uuid, &op);
    if (SUCCEEDED(hr)) hr = awaitOp(op.Get(), 10000, quit);
    ComPtr<IGattCharacteristicsResult> res;
    if (SUCCEEDED(hr)) hr = op->GetResults(&res);
    if (FAILED(hr) || !res) { err = hrText("Reading characteristics", hr); return false; }
    GattCommunicationStatus st;
    res->get_Status(&st);
    if (st != GattCommunicationStatus_Success) { err = "Device refused the characteristic query"; return false; }
    ComPtr<IVectorView<GattCharacteristic*>> list;
    res->get_Characteristics(&list);
    unsigned n = 0;
    if (list) list->get_Size(&n);
    if (!n) { err = "Marstek characteristic not found"; return false; }
    return SUCCEEDED(list->GetAt(0, &out)) && out;
}

bool BleSession::connect(uint64_t addr, HANDLE quitEvt, std::string& err) {
    close();
    p_->quit = quitEvt;
    ComPtr<IBluetoothLEDeviceStatics> statics;
    HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_Devices_Bluetooth_BluetoothLEDevice).Get(),
                                        __uuidof(IBluetoothLEDeviceStatics), (void**)statics.GetAddressOf());
    if (FAILED(hr)) { err = hrText("Bluetooth", hr); return false; }

    ComPtr<IAsyncOperation<BluetoothLEDevice*>> devOp;
    hr = statics->FromBluetoothAddressAsync(addr, &devOp);
    if (SUCCEEDED(hr)) hr = awaitOp(devOp.Get(), 10000, quitEvt);
    if (SUCCEEDED(hr)) hr = devOp->GetResults(&p_->dev);
    if (FAILED(hr) || !p_->dev) {
        err = FAILED(hr) ? hrText("Opening the Bluetooth device", hr) : "Bluetooth device not found (out of range or off?)";
        close();
        return false;
    }

    // Uncached service query: this is what makes Windows actually connect.
    ComPtr<IBluetoothLEDevice3> d3;
    if (FAILED(hr = p_->dev.As(&d3))) { err = hrText("Bluetooth", hr); close(); return false; }
    ComPtr<IAsyncOperation<GattDeviceServicesResult*>> svcOp;
    hr = d3->GetGattServicesForUuidWithCacheModeAsync(kService, BluetoothCacheMode_Uncached, &svcOp);
    if (SUCCEEDED(hr)) hr = awaitOp(svcOp.Get(), 20000, quitEvt);
    ComPtr<IGattDeviceServicesResult> svcRes;
    if (SUCCEEDED(hr)) hr = svcOp->GetResults(&svcRes);
    if (FAILED(hr) || !svcRes) { err = hrText("Connecting", hr); close(); return false; }
    GattCommunicationStatus st;
    svcRes->get_Status(&st);
    if (st == GattCommunicationStatus_Unreachable) {
        err = "Device unreachable. Is it in range, and is the Marstek app disconnected?";
        close();
        return false;
    }
    if (st != GattCommunicationStatus_Success) { err = "Device refused the connection"; close(); return false; }
    ComPtr<IVectorView<GattDeviceService*>> services;
    svcRes->get_Services(&services);
    unsigned n = 0;
    if (services) services->get_Size(&n);
    if (!n || FAILED(services->GetAt(0, &p_->svc)) || !p_->svc) {
        err = "This device does not offer the Marstek Bluetooth service";
        close();
        return false;
    }

    ComPtr<IGattDeviceService3> s3;
    if (FAILED(hr = p_->svc.As(&s3))) { err = hrText("Bluetooth", hr); close(); return false; }
    if (!firstCharacteristic(s3.Get(), kTxChar, quitEvt, p_->tx, err) ||
        !firstCharacteristic(s3.Get(), kRxChar, quitEvt, p_->rx, err)) {
        close();
        return false;
    }

    auto* handler = new OnValue(p_->sink);
    hr = p_->rx->add_ValueChanged(handler, &p_->tok);
    handler->Release();
    if (FAILED(hr)) { err = hrText("Subscribing", hr); close(); return false; }
    p_->subscribed = true;

    ComPtr<IAsyncOperation<GattCommunicationStatus>> cccd;
    hr = p_->rx->WriteClientCharacteristicConfigurationDescriptorAsync(
        GattClientCharacteristicConfigurationDescriptorValue_Notify, &cccd);
    if (SUCCEEDED(hr)) hr = awaitOp(cccd.Get(), 10000, quitEvt);
    GattCommunicationStatus cst = GattCommunicationStatus_Unreachable;
    if (SUCCEEDED(hr)) hr = cccd->GetResults(&cst);
    if (FAILED(hr) || cst != GattCommunicationStatus_Success) {
        err = FAILED(hr) ? hrText("Enabling notifications", hr) : "Device refused notifications";
        close();
        return false;
    }
    // Give the device a moment after subscribing (the Web Bluetooth tool waits too).
    if (quitEvt && WaitForSingleObject(quitEvt, 500) == WAIT_OBJECT_0) { close(); return false; }
    return true;
}

// Pulls one complete frame for `cmd` out of the receive buffer, if present.
static bool extractFrame(std::vector<uint8_t>& buf, uint8_t cmd, std::vector<uint8_t>& payload) {
    for (;;) {
        size_t i = 0;
        while (i < buf.size() && buf[i] != 0x73) ++i;
        buf.erase(buf.begin(), buf.begin() + i);
        if (buf.size() < 2) return false;
        size_t len = buf[1];
        if (len < 5) { buf.erase(buf.begin()); continue; }
        if (buf.size() < len) return false;
        std::vector<uint8_t> f(buf.begin(), buf.begin() + len);
        buf.erase(buf.begin(), buf.begin() + len);
        if (f[2] != 0x23) continue;
        if (f[3] != cmd) continue;
        payload.assign(f.begin() + 4, f.end() - 1);
        return true;
    }
}

bool BleSession::query(uint8_t cmd, std::vector<uint8_t>& payload, DWORD timeoutMs, std::string& err) {
    if (!p_->tx) { err = "Not connected"; return false; }
    std::vector<uint8_t> frame{0x73, 5, 0x23, cmd};
    uint8_t x = 0;
    for (uint8_t b : frame) x ^= b;
    frame.push_back(x);

    for (int attempt = 0; attempt < 2; ++attempt) {
        { std::lock_guard<std::mutex> l(p_->sink->m); p_->sink->buf.clear(); }
        ComPtr<IBuffer> buf;
        HRESULT hr = makeBuffer(frame, buf);
        ComPtr<IAsyncOperation<GattCommunicationStatus>> op;
        if (SUCCEEDED(hr)) hr = p_->tx->WriteValueWithOptionAsync(buf.Get(), GattWriteOption_WriteWithoutResponse, &op);
        if (SUCCEEDED(hr)) hr = awaitOp(op.Get(), 5000, p_->quit);
        GattCommunicationStatus st = GattCommunicationStatus_Unreachable;
        if (SUCCEEDED(hr)) hr = op->GetResults(&st);
        if (FAILED(hr) || st != GattCommunicationStatus_Success) {
            err = FAILED(hr) ? hrText("Sending", hr) : "Device did not accept the request";
            continue;
        }
        DWORD start = GetTickCount();
        while (GetTickCount() - start < timeoutMs) {
            HANDLE hs[2] = {p_->sink->evt, p_->quit};
            DWORD w = WaitForMultipleObjects(p_->quit ? 2 : 1, hs, FALSE, 200);
            if (w == WAIT_OBJECT_0 + 1) { err = "Cancelled"; return false; }
            std::lock_guard<std::mutex> l(p_->sink->m);
            if (extractFrame(p_->sink->buf, cmd, payload)) return true;
        }
        char b[64];
        snprintf(b, sizeof b, "No reply to Bluetooth command 0x%02X", cmd);
        err = b;
    }
    return false;
}

void BleSession::close() {
    if (p_->rx && p_->subscribed) p_->rx->remove_ValueChanged(p_->tok);
    p_->subscribed = false;
    p_->tx.Reset();
    p_->rx.Reset();
    ComPtr<IClosable> c;
    if (p_->svc && SUCCEEDED(p_->svc.As(&c))) c->Close();
    p_->svc.Reset();
    c.Reset();
    if (p_->dev && SUCCEEDED(p_->dev.As(&c))) c->Close();
    p_->dev.Reset();
}
