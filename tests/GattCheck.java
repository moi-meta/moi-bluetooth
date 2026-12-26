package org.moi.bluetooth;

import static org.moi.bluetooth.SerialCheck.*;

public final class GattCheck {
    public static void main(String[] args) throws Exception {
        int[] calls = {0,0};
        Object attribute = new Object();
        GattQueue first = new GattQueue(() -> calls[1]++);
        GattQueue.Start start = () -> { calls[0]++; return true; };
        Reply a = new Reply(1), b = new Reply(2), c = new Reply(3);
        first.submit(a,"read",attribute,start);
        first.submit(b,"write",attribute,start);
        first.submit(c,"subscribe",attribute,start);
        check(calls[0] == 1);
        check(!first.finish("write",attribute,0,new byte[0]));
        check(!first.finish("read",new Object(),0,new byte[0]));
        check(first.finish("read",attribute,0,new byte[]{9}));
        check(((byte[])a.get())[0] == 9 && calls[0] == 2);
        // Timeout on an in-flight write invalidates the entire connection.
        b.fail("timeout");
        first.cancel(2);
        check("timeout".equals(b.get()) && "cancelled".equals(c.get()) && calls[1] == 1);
        GattQueue current = new GattQueue(() -> calls[1]++);
        Reply fresh = new Reply(4);
        current.submit(fresh,"write",attribute,start);
        check(!first.finish("write",attribute,0,new byte[0]) && fresh.active());
        check(current.finish("write",attribute,5,new byte[0]));
        check("gatt-5".equals(fresh.get()));
        Reply denied = new Reply(5);
        current.submit(denied,"read",attribute,() -> { throw new SecurityException(); });
        check("permission-denied".equals(denied.get()));
        Reply subscribe = new Reply(6);
        current.submit(subscribe,"subscribe",attribute,start);
        for (int i=7;i<=13;i++) current.submit(new Reply(i),"read",attribute,start);
        Reply overflow = new Reply(14);
        current.submit(overflow,"read",attribute,start);
        check("busy".equals(overflow.get()));
        current.cancel(8);
        check(current.finish("subscribe",attribute,0,new byte[0]));
        check(subscribe.get() instanceof byte[]);
        current.close("paused");
        current.close("closed");
        check(calls[1] == 2);
        System.out.println("PASS serialized GATT operations, subscription, timeout, denied grant and stale reconnect callbacks");
    }
}
