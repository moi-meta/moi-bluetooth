package org.moi.bluetooth;

import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.content.pm.PackageManager;
import android.os.Build;
import java.nio.charset.StandardCharsets;
import org.json.JSONArray;
import org.moi.scheme.MoiService;

abstract class Host implements MoiService {
    static final byte[] EMPTY = new byte[0];
    Activity activity;
    Channel channel;
    BluetoothAdapter adapter;
    boolean paused;

    public final void attach(Activity owner, Channel sink) {
        activity = owner;
        channel = sink;
        BluetoothManager manager = owner.getSystemService(BluetoothManager.class);
        adapter = manager == null ? null : manager.getAdapter();
    }
    public final void update(String settings, boolean rtl) {
        channel.emit("ready", Integer.toString(Build.VERSION.SDK_INT));
    }
    public void resume() { paused = false; }
    public void pause() { paused = true; release("paused"); }
    public final void close() {
        paused = true;
        release("closed");
        activity = null;
        channel = null;
        adapter = null;
    }
    abstract void release(String reason);
    abstract void submit(String name, byte[] data, Request reply) throws Exception;
    boolean scanning(String name) { return false; }
    boolean available() { return adapter != null; }

    abstract int capabilities();
    boolean openSettings(Request reply) { return false; }
    final boolean denied(String name) {
        return activity.checkSelfPermission("android.permission." + name) != PackageManager.PERMISSION_GRANTED;
    }
    final String state(boolean scan) {
        if (paused) return "paused";
        if (!available()) return "unsupported";
        if (Build.VERSION.SDK_INT >= 31 && denied("BLUETOOTH_CONNECT")) return "connect-denied";
        if (scan && denied(Build.VERSION.SDK_INT >= 31 ? "BLUETOOTH_SCAN" : "ACCESS_FINE_LOCATION"))
            return "scan-denied";
        return adapter.isEnabled() ? "ready" : "disabled";
    }
    public final void command(String name, byte[] data, Request reply) {
        try {
            if ("capabilities".equals(name)) {
                if (data.length != 0) reply.fail("invalid");
                else reply.succeed(new byte[]{(byte)capabilities()});
                return;
            }
            if ("settings".equals(name)) {
                if (data.length != 0) reply.fail("invalid");
                else if (paused) reply.fail("paused");
                else if (!openSettings(reply)) reply.fail("unsupported");
                return;
            }
            String status = state(scanning(name));
            if ("status".equals(name)) reply.succeed(bytes(status));
            else if (!"ready".equals(status) && !"disconnect".equals(name)) reply.fail(status);
            else submit(name, data, reply);
        } catch (SecurityException e) { reply.fail("permission-denied"); }
          catch (IllegalArgumentException e) { reply.fail("invalid"); }
          catch (Exception e) { reply.fail("unavailable"); }
    }
    static byte[] bytes(String text) { return text.getBytes(StandardCharsets.UTF_8); }
    static String string(byte[] value) { return new String(value, StandardCharsets.UTF_8); }
    static JSONArray device(BluetoothDevice d) {
        String name = d.getName();
        return new JSONArray().put(d.getAddress()).put(name == null ? "" : name).put(d.getBondState() == BluetoothDevice.BOND_BONDED);
    }
}
