package org.moi.bluetooth;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Build;
import java.util.LinkedHashMap;
import org.json.JSONArray;

public final class Discovery extends Host {
    int capabilities() { return 2; }
    private Request pending;
    private BroadcastReceiver receiver;
    private final LinkedHashMap<String,JSONArray> devices = new LinkedHashMap<>();
    boolean scanning(String name) { return true; }
    void submit(String name, byte[] data, Request reply) {
        if (!"scan".equals(name)) { reply.fail("invalid"); return; }
        if (pending != null || adapter.isDiscovering()) { reply.fail("busy"); return; }
        IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_FOUND);
        filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        BroadcastReceiver listener = new BroadcastReceiver() {
            @Override public void onReceive(Context owner, Intent intent) {
                if (pending != reply || !reply.active()) return;
                if (BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(intent.getAction())) {
                    release(null);
                    return;
                }
                try {
                    BluetoothDevice d = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
                    if (d != null && devices.size() < 128) devices.put(d.getAddress(), device(d));
                } catch (SecurityException e) { release("permission-denied"); }
            }
        };
        if (Build.VERSION.SDK_INT >= 33) activity.registerReceiver(listener,filter,Context.RECEIVER_EXPORTED);
        else activity.registerReceiver(listener,filter);
        receiver = listener;
        pending = reply;
        try {
            if (!adapter.startDiscovery()) release("unavailable");
        } catch (RuntimeException e) { release("scan-failed"); }
    }
    public void cancel(long id) { if (pending != null && pending.id() == id) release("cancelled"); }
    void release(String reason) {
        if (pending == null) return;
        Request reply = pending;
        pending = null;
        activity.unregisterReceiver(receiver);
        receiver = null;
        if (reason == null) reply.succeed(bytes(new JSONArray(devices.values()).toString()));
        else {
            try { adapter.cancelDiscovery(); } catch (RuntimeException ignored) {}
            reply.fail(reason);
        }
        devices.clear();
    }
}
