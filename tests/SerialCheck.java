package org.moi.bluetooth;

import java.io.*;
import java.util.Arrays;
import java.util.concurrent.*;
import org.moi.scheme.MoiService.Request;

// Deterministic peer with an interruptible pending read and stalled writer.
public final class SerialCheck {
    static final class Reply implements Request {
        final long id;
        final CompletableFuture<Object> result = new CompletableFuture<>();
        Reply(long id) { this.id = id; }
        public long id() { return id; }
        public boolean active() { return !result.isDone(); }
        public boolean fail(String reason) { return result.complete(reason); }
        public boolean succeed(byte[] bytes) { return result.complete(bytes); }
        Object get() throws Exception { return result.get(3,TimeUnit.SECONDS); }
    }
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }
    public static void main(String[] args) throws Exception {
        CountDownLatch blocked = new CountDownLatch(1);
        CountDownLatch release = new CountDownLatch(1);
        ByteArrayOutputStream bytes = new ByteArrayOutputStream();
        PipedInputStream input = new PipedInputStream();
        PipedOutputStream peer = new PipedOutputStream(input);
        SerialLink link = new SerialLink(new SerialLink.Pipe() {
            public void connect() {}
            public InputStream input() { return input; }
            public OutputStream output() {
                return new OutputStream() {
                    public void write(int v) throws IOException {
                        blocked.countDown();
                        try { release.await(); }
                        catch (InterruptedException e) { throw new IOException(e); }
                        bytes.write(v);
                    }
                };
            }
            public void close() throws IOException { peer.close(); input.close(); }
        });
        try {
            Reply start = new Reply(1);
            link.connect(start);
            check(start.get() instanceof byte[]);
            Reply first = new Reply(2);
            link.write(new byte[]{1},first);
            check(blocked.await(2,TimeUnit.SECONDS));
            Reply last = null;
            for (int i=2;i<=5;i++) {
                last = new Reply(i+2);
                link.write(new byte[]{(byte)i},last);
            }
            Reply extra = new Reply(8);
            link.write(new byte[]{6},extra);
            check("busy".equals(extra.get()));
            Reply read = new Reply(9), second = new Reply(10);
            link.read(1,read);
            link.read(1,second);
            check("busy".equals(second.get()));
            peer.write(42);
            peer.flush();
            check(Arrays.equals((byte[])read.get(),new byte[]{42}));
            release.countDown();
            check(last.get() instanceof byte[]);
            check(Arrays.equals(bytes.toByteArray(),new byte[]{1,2,3,4,5}));
            Reply wait = new Reply(11);
            link.read(3,wait);
            link.cancel(9);
            check(link.live());
            link.cancel(11);
            check("cancelled".equals(wait.get()) && !link.live());
            Reply stale = new Reply(12);
            link.write(new byte[]{1},stale);
            check("disconnected".equals(stale.get()));
        } finally { link.close("closed"); }
        System.out.println("PASS serialized writes, overflow, concurrent read, cancellation and stale disconnect");
    }
}
