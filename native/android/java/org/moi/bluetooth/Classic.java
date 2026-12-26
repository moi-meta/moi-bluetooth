package org.moi.bluetooth;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothSocket;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.UUID;
import org.json.JSONArray;

public final class Classic extends Host {
    private SerialLink link;
    @Override void submit(String name, byte[] data, Request reply) throws Exception {
        switch (name) {
            case "paired": {
                JSONArray list = new JSONArray();
                for (BluetoothDevice d : adapter.getBondedDevices()) list.put(device(d));
                reply.succeed(bytes(list.toString()));
                break;
            }
            case "connect": {
                if (link != null && link.live()) { reply.fail("busy"); break; }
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
    public void cancel(long id) { if (link != null) link.cancel(id); }
    void release(String reason) {
        if (link != null) link.close(reason);
        link = null;
    }
}
