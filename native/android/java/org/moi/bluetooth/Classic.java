package org.moi.bluetooth;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothSocket;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Build;
import android.provider.Settings;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.UUID;
import org.json.JSONArray;

public final class Classic extends Host {
    private SerialLink link;
    private Bond bond;
    private boolean canPair() {
        return Build.VERSION.SDK_INT >= 31 || !denied("BLUETOOTH_ADMIN");
    }
    int capabilities() { return 1 | 8 | (canPair() ? 16 : 0); }
    boolean openSettings(Request reply) {
        activity.startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS));
        reply.succeed(EMPTY);
        return true;
    }

    private Bond.Peer observer(BluetoothDevice device) {
        return new Bond.Peer() {
            private BroadcastReceiver listener;
            public int state() { return device.getBondState(); }
            public boolean start() { return device.createBond(); }
            public void watch(Runnable changed) {
                listener = new BroadcastReceiver() {
                    public void onReceive(Context context, Intent event) {
                        if (BluetoothDevice.ACTION_BOND_STATE_CHANGED.equals(event.getAction()) &&
                            device.equals(event.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE))) changed.run();
                    }
                };
                IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_BOND_STATE_CHANGED);
                if (Build.VERSION.SDK_INT >= 33) activity.registerReceiver(listener,filter,Context.RECEIVER_EXPORTED);
                else activity.registerReceiver(listener,filter);
            }
            public void unwatch() { activity.unregisterReceiver(listener); }
        };
    }
    @Override void submit(String name, byte[] data, Request reply) throws Exception {
        switch (name) {
            case "pair": {
                if (data.length != 17) { reply.fail("invalid"); break; }
                if (!canPair()) { reply.fail("permission-denied"); break; }
                if ((bond != null && bond.pending()) || (link != null && link.live())) {
                    reply.fail("busy"); break;
                }
                BluetoothDevice peer = adapter.getRemoteDevice(string(data));
                bond = new Bond(observer(peer),reply);
                bond.begin();
                break;
            }
            case "paired": {
                JSONArray list = new JSONArray();
                for (BluetoothDevice d : adapter.getBondedDevices()) list.put(device(d));
                reply.succeed(bytes(list.toString()));
                break;
            }
            case "connect": {
                if ((bond != null && bond.pending()) || (link != null && link.live())) { reply.fail("busy"); break; }
                String[] args = string(data).split("\n",-1);
                if (args.length != 2) { reply.fail("invalid"); break; }
                BluetoothDevice peer = adapter.getRemoteDevice(args[0]);
                if (peer.getBondState() != BluetoothDevice.BOND_BONDED) { reply.fail("not-paired"); break; }
                BluetoothSocket socket = peer.createRfcommSocketToServiceRecord(UUID.fromString(args[1]));
                link = new SerialLink(new SerialLink.Pipe() {
                    public void connect() throws IOException { socket.connect(); }
                    public InputStream input() throws IOException { return socket.getInputStream(); }
                    public OutputStream output() throws IOException { return socket.getOutputStream(); }
                    public void close() throws IOException { socket.close(); }
                });
                link.connect(reply);
                break;
            }
            case "disconnect": release("disconnected"); reply.succeed(EMPTY); break;
            case "read":
                if (link == null) reply.fail("disconnected");
                else link.read(Integer.parseInt(string(data)),reply);
                break;
            case "write":
                if (link == null) reply.fail("disconnected");
                else link.write(data,reply);
                break;
            default: reply.fail("invalid");
        }
    }
    public void cancel(long id) {
        if (bond != null) bond.cancel(id);
        if (link != null) link.cancel(id);
    }
    void release(String reason) {
        // The system confirmation activity may pause the owner. Its request
        // still has a host deadline and is retired on disconnect or disposal.
        if (bond != null && !"paused".equals(reason)) {
            bond.finish(reason);
            bond = null;
        }
        if (link != null) link.close(reason);
        link = null;
    }
}
