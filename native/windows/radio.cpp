#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Bluetooth.Rfcomm.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Networking.h>
#include <winrt/Windows.Networking.Sockets.h>
#include <winrt/Windows.Storage.Streams.h>
#include "bt_protocol.h"
#ifdef BT_GATT_HEADER
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#endif
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace {
using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Enumeration;
using namespace Windows::Storage::Streams;
using namespace Windows::Networking::Sockets;
using Windows::Foundation::IAsyncInfo;
using Lock = std::lock_guard<std::mutex>;
using Bytes = std::vector<uint8_t>;
#ifdef BT_GATT_HEADER
using namespace GenericAttributeProfile;
using namespace Advertisement;
#endif

std::string address(uint64_t a) {
    char text[18];
    for (int i = 0; i < 6; i++)
        snprintf(text + i * 3, 18 - i * 3, i == 5 ? "%02X" : "%02X:", unsigned(a >> (40 - 8*i)) & 255);
    return text;
}
uint64_t number(std::string s) {
    s.erase(std::remove(s.begin(), s.end(), ':'), s.end());
    return std::stoull(s, nullptr, 16);
}
std::string quote(std::string const &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out += '\\';
        out += c < 32 ? ' ' : c;
    }
    return out + "\"";
}

struct DeviceList {
    std::mutex guard;
    std::map<uint64_t, std::string> rows;
    void put(uint64_t id, hstring const &name, bool paired, std::string extra = "") {
        Lock lock(guard);
        if (!id || (rows.size() >= 128 && !rows.count(id))) return;
        rows[id] = "[" + quote(address(id)) + "," + quote(to_string(name)) +
            (paired ? ",true" : ",false") + extra + "]";
    }
    std::string json() {
        Lock lock(guard);
        std::string result = "[";
        for (auto const &r : rows) {
            if (result.size() > 1) result += ",";
            result += r.second;
        }
        return result + "]";
    }
};

struct Job {
    Sint64 id;
    std::string name, data;
    unsigned epoch;
};

struct Lane {
    std::deque<Job> queue;
    Sint64 current = 0;
    IAsyncInfo operation{nullptr};
    std::thread thread;
};

const char *pairError(DevicePairingResultStatus status) {
    using Result = DevicePairingResultStatus;
    switch (status) {
        case Result::Paired:
        case Result::AlreadyPaired: return nullptr;
        case Result::ConnectionRejected:
        case Result::RejectedByHandler: return "rejected";
        case Result::AccessDenied:
        case Result::AuthenticationNotAllowed: return "permission-denied";
        case Result::PairingCanceled: return "cancelled";
        case Result::OperationAlreadyInProgress: return "busy";
        case Result::AuthenticationTimeout: return "timeout";
        default: return "pair-failed";
    }
}

struct Radio {
    Sint64 mount;
    BtMode mode;
    std::mutex mutex;
    std::condition_variable changed;
    Lane main, reads;
    bool paused = false, quit = false;
    unsigned epoch = 0;
    unsigned readerEpoch = 0;
    StreamSocket socket{nullptr};
    DataReader reader{nullptr};
    DataWriter writer{nullptr};
    BluetoothDevice peer{nullptr};
#ifdef BT_GATT_HEADER
    struct Connection {
        BluetoothLEDevice device{nullptr};
        event_token lost{};
        std::vector<GattDeviceService> services;
        std::map<std::string,GattCharacteristic> chars;
        std::map<std::string,event_token> subscriptions;
        std::shared_ptr<std::atomic_bool> live = std::make_shared<std::atomic_bool>(false);
        ~Connection() {
            live->store(false);
            try {
                for (auto const &s : subscriptions) chars.at(s.first).ValueChanged(s.second);
                if (device && lost.value) device.ConnectionStatusChanged(lost);
                for (auto &s : services) s.Close();
                if (device) device.Close();
            } catch (...) {}
        }
    };
    std::unique_ptr<Connection> link;
#endif
    Radio(Sint64 id, BtMode kind) : mount(id), mode(kind) {
        main.thread = std::thread([this]{ worker(main); });
        if (mode == BT_CLASSIC) {
            try { reads.thread = std::thread([this]{ worker(reads); }); }
            catch (...) { shutdown(); throw; }
        }
        moi_service_emit(id, "ready", "windows");
    }

    // Only the main worker owns GATT and stream teardown. A concurrent read
    // holds its own WinRT reference and cannot consume from a new socket.
    void reset() {
        StreamSocket old{nullptr};
        {
            Lock lock(mutex);
            old = std::move(socket);
            reader = nullptr;
            writer = nullptr;
        }
        try { if (old) old.Close(); } catch (...) {}
        peer = nullptr;
#ifdef BT_GATT_HEADER
        link.reset();
#endif
    }
    void interrupt(const char *reason) {
        ++epoch;
        for (auto l : {&main,&reads}) {
            if (l->current) bt_error(l->current, reason);
            for (auto &j : l->queue) bt_error(j.id, reason);
            l->queue.clear();
            try { if (l->operation) l->operation.Cancel(); } catch (...) {}
        }
        changed.notify_all();
    }
    void shutdown() {
        {
            Lock lock(mutex);
            quit = true;
            interrupt("closed");
        }
        if (reads.thread.joinable()) reads.thread.join();
        main.thread.join();
    }
    void stop(const char *reason) {
        interrupt(reason);
        // The generation is already invalid. Serialize physical teardown
        // before any reconnect without waiting for a worker on an idle link.
        main.queue.push_back({0,"disconnect","",epoch});
        changed.notify_all();
    }
    void cancel(Sint64 id) {
        Lock lock(mutex);
        for (auto l : {&main,&reads}) {
            if (l->current == id) { stop("disconnected"); return; }
            for (auto i = l->queue.begin(); i != l->queue.end(); ++i)
                if (i->id == id) { l->queue.erase(i); return; }
        }
    }
    void submit(Sint64 id, const char *name, const void *buf, int n) {
        Lock lock(mutex);
        if (!bt_valid(mode,name,buf,n)) return bt_error(id,"invalid");
        if (!strcmp(name,"capabilities")) return bt_capabilities(id,mode,true,true);
        if (!strcmp(name,"disconnect")) {
            stop("disconnected");
            bt_text(id,"");
            return;
        }
        if (paused) {
            if (!strcmp(name,"status")) bt_text(id,"paused"); else bt_error(id,"paused");
            return;
        }
        if (!strcmp(name,"pair") && (main.current || !main.queue.empty() || socket))
            return bt_error(id,"busy");
        Lane &lane = mode == BT_CLASSIC && !strcmp(name,"read") ? reads : main;
        if (&lane == &reads && (!reader || readerEpoch != epoch)) return bt_error(id,"disconnected");
        const size_t limit = mode == BT_CLASSIC ? 5 : 8;
        if ((&lane == &reads && (lane.current || !lane.queue.empty())) ||
            lane.queue.size() + (lane.current != 0) >= limit)
            return bt_error(id, "busy");
        lane.queue.push_back({id,name,n ? std::string((const char *)buf,n) : "",epoch});
        changed.notify_all();
    }

    template<typename Op> auto wait(Job const &j, Op const &op) {
        auto &lane = mode == BT_CLASSIC && j.name == "read" ? reads : main;
        {
            Lock lock(mutex);
            if (j.epoch != epoch) { op.Cancel(); throw "cancelled"; }
            lane.operation = op.template as<IAsyncInfo>();
        }
        return op.get();
    }
    void delay(Job const &j, int ms) {
        std::unique_lock lock(mutex);
        if (changed.wait_for(lock,std::chrono::milliseconds(ms),[&]{ return j.epoch != epoch; }))
            throw "cancelled";
    }
    void worker(Lane &lane) {
        init_apartment(apartment_type::multi_threaded);
        for (;;) {
            Job j;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock,[&]{return quit || !lane.queue.empty();});
                if (quit) break;
                j = std::move(lane.queue.front());
                lane.queue.pop_front();
                lane.current = j.id;
            }
            const char *error = nullptr;
            try { process(j); }
            catch (char const *message) { error = message; }
            catch (hresult_access_denied const &) { error = "permission-denied"; }
            catch (...) { error = "unavailable"; }
            Lock lock(mutex);
            lane.operation = nullptr;
            lane.current = 0;
            if (error && j.epoch == epoch) {
                bt_error(j.id, error);
                if (socket && (!strcmp(error,"unavailable") || !strcmp(error,"disconnected"))) {
                    stop("disconnected");
                    moi_service_emit(mount,"disconnected","stream");
                }
            }
        }
        if (&lane == &main) reset();
        uninit_apartment();
    }

    void process(Job const &j) {
        if (j.name == "disconnect") { reset(); return; }
        if (mode == BT_CLASSIC && j.name == "read") {
            DataReader r{nullptr};
            { Lock lock(mutex); if (readerEpoch == j.epoch) r = reader; }
            if (!r) throw "disconnected";
            auto count = wait(j,r.LoadAsync(std::stoi(j.data)));
            if (!count) throw "disconnected";
            Bytes data(count);
            r.ReadBytes(data);
            moi_service_reply(j.id,true,data.data(),(int)count);
            return;
        }
        if (mode == BT_CLASSIC && j.name == "write") {
            if (!writer) throw "disconnected";
            writer.WriteBytes(array_view<const uint8_t>((const uint8_t*)j.data.data(),(const uint8_t*)j.data.data()+j.data.size()));
            if (wait(j,writer.StoreAsync()) != j.data.size()) throw "disconnected";
            bt_text(j.id,"");
            return;
        }
#ifdef BT_GATT_HEADER
        if (mode == BT_BLE && j.name != "connect" && j.name != "scan" && j.name != "status")
            return gatt(j);
#endif
        if (j.name == "settings") {
            auto result = ShellExecuteW(nullptr,L"open",L"ms-settings:bluetooth",nullptr,nullptr,SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(result) <= 32) throw "unavailable";
            bt_text(j.id,"");
            return;
        }
        auto adapter = wait(j,BluetoothAdapter::GetDefaultAsync());
        const char *state = "unsupported";
        if (adapter && (mode == BT_BLE ? adapter.IsLowEnergySupported() : adapter.IsClassicSupported())) {
            auto radio = wait(j,adapter.GetRadioAsync());
            state = !radio ? "connect-denied" :
                    radio.State() == Windows::Devices::Radios::RadioState::On ? "ready" : "disabled";
        }
        if (j.name == "status") { bt_text(j.id,state); return; }
        if (strcmp(state,"ready")) throw state;
#ifdef BT_GATT_HEADER
        if (mode == BT_BLE) return lowEnergy(j);
#endif
        if (j.name == "pair") {
            auto selector = BluetoothDevice::GetDeviceSelectorFromBluetoothAddress(number(j.data));
            auto matches = wait(j,DeviceInformation::FindAllAsync(selector));
            if (matches.Size() != 1) throw "unavailable";
            auto info = matches.GetAt(0).Pairing();
            if (!info.IsPaired()) {
                if (!info.CanPair()) throw "unavailable";
                // Use the system consent UI. Never register a PIN handler.
                { Lock lock(mutex); if (j.epoch != epoch) throw "cancelled"; }
                auto result = wait(j,info.PairAsync());
                if (auto reason = pairError(result.Status())) throw reason;
            }
            bt_text(j.id,"");
            return;
        }
        if (j.name == "paired") {
            DeviceList devices;
            auto list = wait(j, DeviceInformation::FindAllAsync(BluetoothDevice::GetDeviceSelectorFromPairingState(true)));
            for (auto const &d : list) {
                auto p = wait(j,BluetoothDevice::FromIdAsync(d.Id()));
                if (p && p.DeviceInformation().Pairing().IsPaired()) devices.put(p.BluetoothAddress(),d.Name(),true);
            }
            bt_text(j.id,devices.json().c_str());
            return;
        }
#ifdef BT_INQUIRY_SECONDS
        if (j.name == "scan") {
            auto devices = std::make_shared<DeviceList>();
            auto query = BluetoothDevice::GetDeviceSelectorFromPairingState(false);
            auto watcher = DeviceInformation::CreateWatcher(query, {L"System.Devices.Aep.DeviceAddress"},
                                                             DeviceInformationKind::AssociationEndpoint);
            watcher.Added([devices](auto const &,DeviceInformation const &d){
                try {
                    auto v = unbox_value<hstring>(d.Properties().Lookup(L"System.Devices.Aep.DeviceAddress"));
                    devices->put(number(to_string(v)),d.Name(),d.Pairing().IsPaired());
                } catch (...) {}
            });
            watcher.Updated([](auto const &, auto const &){});
            watcher.Removed([](auto const &, auto const &){});
            watcher.Start();
            try { delay(j,1000*BT_INQUIRY_SECONDS); } catch (...) { watcher.Stop(); throw; }
            watcher.Stop();
            bt_text(j.id,devices->json().c_str());
            return;
        }
#endif
        if (socket) throw "busy";
        auto device = wait(j,BluetoothDevice::FromBluetoothAddressAsync(number(j.data.substr(0,17))));
        if (!device || !device.DeviceInformation().Pairing().IsPaired()) throw "not-paired";
        auto service = Rfcomm::RfcommServiceId::FromUuid(guid(to_hstring(j.data.substr(18))));
        auto matches = wait(j,device.GetRfcommServicesForIdAsync(service,BluetoothCacheMode::Uncached));
        if (matches.Error() != BluetoothError::Success || matches.Services().Size() != 1) throw "missing-service";
        auto target = matches.Services().GetAt(0);
        StreamSocket stream;
        wait(j,stream.ConnectAsync(target.ConnectionHostName(),target.ConnectionServiceName(),
                                   SocketProtectionLevel::BluetoothEncryptionWithAuthentication));
        DataReader input(stream.InputStream());
        input.InputStreamOptions(InputStreamOptions::Partial);
        DataWriter output(stream.OutputStream());
        {
            Lock lock(mutex);
            if (epoch != j.epoch) throw "cancelled";
            peer = device;
            socket = stream;
            reader = input;
            readerEpoch = j.epoch;
            writer = output;
        }
        if (!bt_text(j.id,"")) reset();
    }

#ifdef BT_GATT_HEADER
    static std::string uuid(guid const &id) {
        auto s = to_string(to_hstring(id));
        if (s.front() == '{') s = s.substr(1,36);
        for (auto &c : s) c = (char)tolower(c);
        return s;
    }
    void lowEnergy(Job const &j) {
        if (link && !link->live->load()) link.reset();
        if (link) throw "busy";
        if (j.name == "scan") {
            auto devices = std::make_shared<DeviceList>();
            auto paired = std::make_shared<std::map<uint64_t,hstring>>();
            auto list = wait(j,DeviceInformation::FindAllAsync(BluetoothLEDevice::GetDeviceSelectorFromPairingState(true)));
            for (auto const &d : list) {
                auto p = wait(j,BluetoothLEDevice::FromIdAsync(d.Id()));
                if (p) (*paired)[p.BluetoothAddress()] = d.Name();
            }
            BluetoothLEAdvertisementWatcher watcher;
            watcher.ScanningMode(BluetoothLEScanningMode::Active);
            watcher.Received([devices,paired](auto const &,BluetoothLEAdvertisementReceivedEventArgs const &a) {
                try {
                    auto id = a.BluetoothAddress();
                    auto name = a.Advertisement().LocalName();
                    bool known = paired->count(id) != 0;
                    if (known && name.empty()) name = paired->at(id);
                    devices->put(id,name,known,","+std::to_string(a.RawSignalStrengthInDBm()));
                } catch (...) {}
            });
            watcher.Start();
            try { delay(j,std::stoi(j.data)); } catch (...) { watcher.Stop(); throw; }
            if (watcher.Status() == BluetoothLEAdvertisementWatcherStatus::Aborted) throw "scan-failed";
            watcher.Stop();
            bt_text(j.id,devices->json().c_str());
            return;
        }
        auto next = std::make_unique<Connection>();
        next->device = wait(j,BluetoothLEDevice::FromBluetoothAddressAsync(number(j.data)));
        if (!next->device) throw "unavailable";
        auto services = wait(j,next->device.GetGattServicesAsync(BluetoothCacheMode::Uncached));
        if (services.Status() != GattCommunicationStatus::Success) throw "connect-failed";
        std::string rows = "[";
        for (auto const &service : services.Services()) {
            next->services.push_back(service);
            auto result = wait(j,service.GetCharacteristicsAsync(BluetoothCacheMode::Uncached));
            if (result.Status() != GattCommunicationStatus::Success) continue;
            auto id = uuid(service.Uuid());
            if (rows.size() > 1) rows += ",";
            rows += "[" + quote(id) + ",[";
            bool first = true;
            for (auto const &c : result.Characteristics()) {
                auto cid = uuid(c.Uuid());
                auto key = id + cid;
                if (!next->chars.emplace(key,c).second) next->chars.at(key) = nullptr;
                if (!first) rows += ",";
                first = false;
                rows += "[" + quote(cid) + "," + std::to_string((unsigned)c.CharacteristicProperties() & 255) + "]";
            }
            rows += "]]";
        }
        rows += "]";
        auto live = next->live;
        next->lost = next->device.ConnectionStatusChanged([live,id=mount](BluetoothLEDevice const &d,auto const &){
            try {
                if (d.ConnectionStatus() == BluetoothConnectionStatus::Disconnected && live->exchange(false))
                    moi_service_emit(id,"disconnected","link");
            } catch (...) {}
        });
        live->store(true);
        if (rows.size() > 1048576) throw "too-large";
        if (bt_text(j.id,rows.c_str())) link = std::move(next);
    }
    void gatt(Job const &j) {
        if (!link || !*link->live) throw "disconnected";
        auto key = j.data.substr(0,72);
        for (auto &c : key) c = (char)tolower(c);
        auto it = link->chars.find(key);
        if (it == link->chars.end() || !it->second) throw "missing-characteristic";
        auto &c = it->second;
        auto flags = (int)c.CharacteristicProperties();
        if (auto error = bt_access(flags,j.name.c_str(),(int)j.data.size()-72)) throw error;
        if (j.name == "read") {
            auto r = wait(j,c.ReadValueAsync(BluetoothCacheMode::Uncached));
            if (r.Status() != GattCommunicationStatus::Success) throw "read-failed";
            Bytes data(r.Value().Length());
            DataReader::FromBuffer(r.Value()).ReadBytes(data);
            moi_service_reply(j.id,true,data.data(),(int)data.size());
        } else if (j.name == "write") {
            DataWriter out;
            auto p = (const uint8_t *)j.data.data();
            out.WriteBytes(array_view<const uint8_t>(p+72,p+j.data.size()));
            auto result = wait(j,c.WriteValueAsync(out.DetachBuffer(),
                flags & 8 ? GattWriteOption::WriteWithResponse : GattWriteOption::WriteWithoutResponse));
            if (result != GattCommunicationStatus::Success) throw "write-failed";
            bt_text(j.id,"");
        } else {
            using Ccc = GattClientCharacteristicConfigurationDescriptorValue;
            bool enable = j.data[72] != 0;
            auto &subs = link->subscriptions;
            if (enable != (subs.count(key) != 0)) {
                if (enable) {
                    subs[key] = c.ValueChanged([live=link->live,id=mount,key](auto const &,GattValueChangedEventArgs const &a){
                        try {
                            if (!*live) return;
                            Bytes data(a.CharacteristicValue().Length());
                            DataReader::FromBuffer(a.CharacteristicValue()).ReadBytes(data);
                            bt_value(id,key.c_str(),key.c_str()+36,data.data(),data.size());
                        } catch (...) {}
                    });
                }
                try {
                    auto result = wait(j,c.WriteClientCharacteristicConfigurationDescriptorAsync(
                        !enable ? Ccc::None : flags & 16 ? Ccc::Notify : Ccc::Indicate));
                    if (result != GattCommunicationStatus::Success) throw "subscribe-failed";
                } catch (...) {
                    if (enable) { c.ValueChanged(subs.at(key)); subs.erase(key); }
                    throw;
                }
                if (!enable) { c.ValueChanged(subs.at(key)); subs.erase(key); }
            }
            bt_text(j.id,"");
        }
    }
#endif
};
template<BtMode Mode> void *start(Sint64 id) {
    try { return new Radio(id,Mode); } catch (...) { return nullptr; }
}
void closeRadio(void *p) {
    auto r = (Radio *)p;
    r->shutdown();
    delete r;
}
void active(void *p, bool enabled) {
    auto r = (Radio *)p;
    Lock lock(r->mutex);
    r->paused = !enabled;
    if (!enabled) r->stop("paused");
}
void cancel(void *p, Sint64 id) { ((Radio *)p)->cancel(id); }
void command(void *p, Sint64 id, const char *name, const void *buf, int n, int) {
    try { ((Radio *)p)->submit(id,name,buf,n); } catch (...) { bt_error(id,"unavailable"); }
}
}
extern "C" const MoiPluginV2 moi_moi_bluetooth_plugin = {};
extern "C" const MoiDesktopService moi_service_moi_bluetooth = {start<BT_CLASSIC>,nullptr,command,cancel,active,closeRadio};
#ifdef BT_INQUIRY_SECONDS
extern "C" const MoiDesktopService moi_service_moi_bluetooth_discovery = {start<BT_DISCOVERY>,nullptr,command,cancel,active,closeRadio};
#endif
#ifdef BT_GATT_HEADER
extern "C" const MoiDesktopService moi_service_moi_bluetooth_ble = {start<BT_BLE>,nullptr,command,cancel,active,closeRadio};
#endif
