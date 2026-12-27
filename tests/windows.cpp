// Run from a Visual Studio developer shell. Use the same WinRT StreamSocket,
// DataReader and DataWriter as RFCOMM with a loopback-only transport.
// cl /std:c++17 /EHsc /O2 /I..\moi\platforms\shared\include /Inative /I"%MOI_SDK%\SDL3-3.4.22\include" tests\windows.cpp windowsapp.lib
#include "../native/windows/radio.cpp"
#include <cassert>
#include <future>
#include <cstdio>

namespace {
std::mutex resultsLock;
std::condition_variable received;
std::map<Sint64,std::string> results;

void expect(Sint64 id, std::string expected) {
    std::unique_lock lock(resultsLock);
    bool ready = received.wait_for(lock,std::chrono::seconds(5),[&]{ return results.count(id); });
    assert(ready && results.at(id) == expected);
}
}
extern "C" bool moi_service_reply(Sint64 id, bool ok, const void *buf, int n) {
    Lock lock(resultsLock);
    auto text = n ? std::string((const char *)buf,n) : "";
    bool accepted = results.emplace(id,(ok ? "ok:" : "error:") + text).second;
    received.notify_all();
    return accepted;
}
extern "C" bool moi_service_emit(Sint64,const char *,const char *) { return true; }

int main() {
    init_apartment(apartment_type::multi_threaded);
    {
        StreamSocketListener listener;
        Windows::Networking::HostName host(L"127.0.0.1");
        std::promise<StreamSocket> incoming;
        auto future = incoming.get_future();
        auto token = listener.ConnectionReceived([&](auto const &, auto const &args) {
            incoming.set_value(args.Socket());
        });
        listener.BindEndpointAsync(host,L"0").get();
        StreamSocket socket;
        socket.ConnectAsync(host,listener.Information().LocalPort()).get();
        auto peer = future.get();
        listener.ConnectionReceived(token);
        listener.Close();
        Radio radio(1,BT_CLASSIC);
        {
            Lock lock(radio.mutex);
            radio.reader = DataReader(socket.InputStream());
            radio.reader.InputStreamOptions(InputStreamOptions::Partial);
            radio.writer = DataWriter(socket.OutputStream());
            radio.socket = socket;
        }
        using Status = DevicePairingResultStatus;
        assert(!pairError(Status::Paired) && !pairError(Status::AlreadyPaired));
        assert(!strcmp(pairError(Status::ConnectionRejected),"rejected"));
        assert(!strcmp(pairError(Status::PairingCanceled),"cancelled"));
        assert(!strcmp(pairError(Status::AccessDenied),"permission-denied"));
        assert(!strcmp(pairError(Status::AuthenticationTimeout),"timeout"));
        assert(!strcmp(pairError(Status::ProtectionLevelCouldNotBeMet),"pair-failed"));
        radio.submit(10,"capabilities",nullptr,0);
        expect(10,std::string("ok:") + char(25));
        radio.submit(11,"settings","bad",3);
        expect(11,"error:invalid");
        radio.submit(12,"pair","00:12:34:56:78:9A",17);
        expect(12,"error:busy");
        radio.submit(1,"read","3",1);
        radio.submit(2,"read","1",1);
        expect(2,"error:busy");
        radio.submit(3,"write","\0\x80\xff",3);
        expect(3,"ok:");
        DataReader reader(peer.InputStream());
        auto n = reader.LoadAsync(3).get();
        assert(n == 3);
        Bytes data(3);
        reader.ReadBytes(data);
        assert(data[0] == 0 && data[1] == 128 && data[2] == 255);
        DataWriter writer(peer.OutputStream());
        writer.WriteBytes(data);
        auto written = writer.StoreAsync().get();
        assert(written == 3);
        expect(1,std::string("ok:\0\x80\xff",6));
        radio.submit(4,"read","3",1);
        radio.submit(5,"disconnect",nullptr,0);
        radio.submit(6,"read","3",1);
        expect(4,"error:disconnected");
        expect(5,"ok:");
        expect(6,"error:disconnected");
        active(&radio,false);
        radio.submit(7,"status",nullptr,0);
        expect(7,"ok:paused");
        radio.submit(8,"settings",nullptr,0);
        expect(8,"error:paused");
        radio.submit(9,"pair","00:12:34:56:78:9A",17);
        expect(9,"error:paused");
        active(&radio,true);
        radio.shutdown();
        peer.Close();
    }
    uninit_apartment();
    puts("PASS WinRT duplex stream, binary framing, backpressure, teardown and stale reads");
}
