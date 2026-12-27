package org.moi.bluetooth;

import android.bluetooth.*;
import android.bluetooth.le.*;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.UUID;
import org.json.JSONArray;

@SuppressWarnings("deprecation") // API 26–32 read and write overloads.
public final class LowEnergy extends Host {
    int capabilities() { return 4; }
    private static final UUID CCC = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");
    private final Handler ui = new Handler(Looper.getMainLooper());
    private Scan scan;
    private Connection link;
    @Override boolean available() {
        return super.available() && activity.getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE);
    }
    @Override boolean scanning(String name) { return "scan".equals(name); }

    private final class Scan extends ScanCallback {
        final BluetoothLeScanner scanner;
        final Request reply;
        final LinkedHashMap<String,JSONArray> devices = new LinkedHashMap<>();
        final Runnable end = () -> finish(null);
        Scan(BluetoothLeScanner scanner, Request request) { this.scanner = scanner; reply = request; }
        @Override public void onScanResult(int type, ScanResult result) {
            if (scan != this || !reply.active()) return;
            try {
                BluetoothDevice peer = result.getDevice();
                String address = peer.getAddress();
                if (devices.size() < 128 || devices.containsKey(address))
                    devices.put(address, device(peer).put(result.getRssi()));
            } catch (SecurityException e) { finish("permission-denied"); }
        }
        @Override public void onScanFailed(int code) { finish("scan-" + code); }
        void finish(String reason) {
            if (scan != this) return;
            scan = null;
            ui.removeCallbacks(end);
            try { scanner.stopScan(this); } catch (RuntimeException ignored) {}
            if (reason == null) reply.succeed(bytes(new JSONArray(devices.values()).toString()));
            else reply.fail(reason);
        }
    }

    private final class Connection extends BluetoothGattCallback {
        final Request opening;
        final GattQueue work = new GattQueue(this::dispose);
        BluetoothGatt client;
        boolean discovering, ready;
        Connection(Request reply) { opening = reply; }
        void dispose() {
            if (link == this) link = null;
            BluetoothGatt old = client;
            client = null;
            if (old == null) return;
            try { old.disconnect(); } catch (RuntimeException ignored) {}
            try { old.close(); } catch (RuntimeException ignored) {}
        }
        void end(String reason) {
            if (!ready) opening.fail(reason);
            work.close(reason);
        }
        boolean current(BluetoothGatt g) { return g == client && link == this; }
        // connectGatt receives the main handler. Callbacks address this
        // connection instance even when the new peer has the same UUIDs.
        @Override public void onConnectionStateChange(BluetoothGatt g, int status, int next) {
            if (!current(g)) return;
            if (status != BluetoothGatt.GATT_SUCCESS || next == BluetoothProfile.STATE_DISCONNECTED) {
                if (ready) channel.emit("disconnected",Integer.toString(status));
                end(status == 0 ? "disconnected" : "gatt-" + status);
            } else if (next == BluetoothProfile.STATE_CONNECTED && !discovering && !ready) {
                discovering = true;
                try { if (!g.discoverServices()) end("discovery-failed"); }
                catch (RuntimeException e) { end("discovery-failed"); }
            }
        }
        @Override public void onServicesDiscovered(BluetoothGatt g, int status) {
            if (!current(g) || !discovering || ready) return;
            discovering = false;
            if (status != 0) { end("gatt-" + status); return; }
            JSONArray services = new JSONArray();
            for (BluetoothGattService s : g.getServices()) {
                JSONArray attributes = new JSONArray();
                for (BluetoothGattCharacteristic c : s.getCharacteristics())
                    attributes.put(new JSONArray().put(c.getUuid().toString()).put(c.getProperties()));
                services.put(new JSONArray().put(s.getUuid().toString()).put(attributes));
            }
            byte[] data = bytes(services.toString());
            if (data.length > 1048576) { end("inventory-too-large"); return; }
            ready = true;
            if (!opening.succeed(data)) end("cancelled");
        }
        @Override public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
            if (Build.VERSION.SDK_INT < 33) onCharacteristicRead(g,c,c.getValue(),status);
        }
        @Override public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value, int status) {
            if (current(g)) work.finish("read",c,status,value == null ? EMPTY : value);
        }
        @Override public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
            if (current(g)) work.finish("write",c,status,EMPTY);
        }
        @Override public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor descriptor, int status) {
            if (current(g) && status != 0) {
                // A failed CCC write leaves the remote and local states ambiguous.
                end("gatt-" + status);
            } else if (current(g)) work.finish("subscribe",descriptor,status,EMPTY);
        }
        @Override public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c) {
            if (Build.VERSION.SDK_INT < 33) onCharacteristicChanged(g,c,c.getValue());
        }
        @Override public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value) {
            if (!current(g) || !ready || value == null || value.length > 512) return;
            JSONArray octets = new JSONArray();
            for (byte b : value) octets.put(b & 255);
            channel.emit("value",new JSONArray().put(c.getService().getUuid().toString())
                .put(c.getUuid().toString()).put(octets).toString());
        }
        BluetoothGattCharacteristic find(UUID service, UUID characteristic) {
            BluetoothGattCharacteristic result = null;
            for (BluetoothGattService s : client.getServices()) {
                if (!service.equals(s.getUuid())) continue;
                for (BluetoothGattCharacteristic c : s.getCharacteristics()) {
                    if (!characteristic.equals(c.getUuid())) continue;
                    if (result != null) throw new IllegalArgumentException("ambiguous");
                    result = c;
                }
            }
            return result;
        }
        boolean write(BluetoothGattCharacteristic c, byte[] bytes, int type) {
            if (Build.VERSION.SDK_INT >= 33) return client.writeCharacteristic(c,bytes,type) == 0;
            c.setWriteType(type);
            return c.setValue(bytes) && client.writeCharacteristic(c);
        }
        boolean subscribe(BluetoothGattCharacteristic c, BluetoothGattDescriptor d, boolean enable, boolean notify) {
            byte[] value = !enable ? BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE :
                notify ? BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE : BluetoothGattDescriptor.ENABLE_INDICATION_VALUE;
            if (!client.setCharacteristicNotification(c,enable)) return false;
            boolean ok = Build.VERSION.SDK_INT >= 33 ? client.writeDescriptor(d,value) == 0
                : d.setValue(value) && client.writeDescriptor(d);
            if (!ok) client.setCharacteristicNotification(c,!enable);
            return ok;
        }
        void command(String name, byte[] data, Request reply) {
            if (!ready) { reply.fail("connecting"); return; }
            if (data.length < 72 || data.length > 584) { reply.fail("invalid"); return; }
            BluetoothGattCharacteristic c = find(UUID.fromString(string(Arrays.copyOfRange(data,0,36))),
                                                  UUID.fromString(string(Arrays.copyOfRange(data,36,72))));
            if (c == null) { reply.fail("missing-characteristic"); return; }
            int flags = c.getProperties();
            switch (name) {
                case "read":
                    if ((flags & BluetoothGattCharacteristic.PROPERTY_READ) == 0) { reply.fail("not-readable"); return; }
                    work.submit(reply,"read",c,() -> client.readCharacteristic(c));
                    return;
                case "write":
                    boolean ack = (flags & BluetoothGattCharacteristic.PROPERTY_WRITE) != 0;
                    if (!ack && (flags & BluetoothGattCharacteristic.PROPERTY_WRITE_NO_RESPONSE) == 0) {
                        reply.fail("not-writable"); return;
                    }
                    if (data.length == 72 || (!ack && data.length > 92)) { reply.fail("invalid-size"); return; }
                    int type = ack ? BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT : BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE;
                    work.submit(reply,"write",c,() -> write(c,Arrays.copyOfRange(data,72,data.length),type));
                    return;
                case "subscribe":
                    BluetoothGattDescriptor d = c.getDescriptor(CCC);
                    boolean notify = (flags & BluetoothGattCharacteristic.PROPERTY_NOTIFY) != 0;
                    if (d == null || (!notify && (flags & BluetoothGattCharacteristic.PROPERTY_INDICATE) == 0)) {
                        reply.fail("not-subscribable"); return;
                    }
                    if (data.length != 73) { reply.fail("invalid"); return; }
                    work.submit(reply,"subscribe",d,() -> subscribe(c,d,data[72] != 0,notify));
                    return;
                default: reply.fail("invalid");
            }
        }
    }

    @Override void submit(String name, byte[] data, Request reply) {
        switch (name) {
            case "scan": {
                int ms = Integer.parseInt(string(data));
                if (ms < 100 || ms > 30000) { reply.fail("invalid"); return; }
                if (scan != null || link != null) { reply.fail("busy"); return; }
                BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
                if (scanner == null) { reply.fail("unavailable"); return; }
                scan = new Scan(scanner,reply);
                try { scanner.startScan(scan); ui.postDelayed(scan.end,ms); }
                catch (RuntimeException e) { scan.finish("scan-failed"); }
                break;
            }
            case "connect": {
                if (link != null || scan != null) { reply.fail("busy"); return; }
                BluetoothDevice peer = adapter.getRemoteDevice(string(data));
                Connection attempt = new Connection(reply);
                link = attempt;
                try {
                    attempt.client = peer.connectGatt(activity,false,attempt,BluetoothDevice.TRANSPORT_LE,
                        BluetoothDevice.PHY_LE_1M_MASK,ui);
                    if (attempt.client == null) attempt.end("connect-failed");
                } catch (RuntimeException e) { attempt.end("connect-failed"); }
                break;
            }
            case "disconnect": release("disconnected"); reply.succeed(EMPTY); break;
            default:
                if (link == null) reply.fail("disconnected");
                else link.command(name,data,reply);
        }
    }
    public void cancel(long id) {
        if (scan != null && scan.reply.id() == id) scan.finish("cancelled");
        if (link != null) {
            if (!link.ready && link.opening.id() == id) link.end("cancelled");
            else link.work.cancel(id);
        }
    }
    void release(String reason) {
        if (scan != null) scan.finish(reason);
        if (link != null) link.end(reason);
    }
}
