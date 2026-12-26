package org.moi.bluetooth;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;
import org.moi.scheme.MoiService.Request;

// One socket generation. Never hand a pending operation to a replacement.
final class SerialLink {
    interface Pipe {
        void connect() throws IOException;
        InputStream input() throws IOException;
        OutputStream output() throws IOException;
        void close() throws IOException;
    }
    private final Pipe pipe;
    private final ThreadPoolExecutor send = worker(4);
    private final ThreadPoolExecutor receive = worker(1);
    private final LinkedHashMap<Long, Request> pending = new LinkedHashMap<>();
    private boolean closed, connected, reading;
    private static ThreadPoolExecutor worker(int bound) {
        return new ThreadPoolExecutor(1, 1, 0, TimeUnit.MILLISECONDS, new ArrayBlockingQueue<>(bound));
    }
    SerialLink(Pipe socket) { pipe = socket; }
    synchronized boolean live() { return !closed; }
    private interface Operation { byte[] run() throws IOException; }
    private synchronized void start(ThreadPoolExecutor executor, Request reply, Operation operation) {
        if (closed) { reply.fail("disconnected"); return; }
        pending.put(reply.id(), reply);
        try {
            executor.execute(() -> {
                if (!reply.active() || !live()) { cancel(reply.id()); return; }
                try {
                    byte[] data = operation.run();
                    synchronized (this) {
                        if (closed) return;
                        pending.remove(reply.id());
                        if (executor == receive) reading = false;
                        if (!reply.succeed(data)) close("cancelled");
                    }
                } catch (IOException | RuntimeException e) {
                    close(e instanceof SecurityException ? "permission-denied" : "io-error");
                }
            });
        } catch (java.util.concurrent.RejectedExecutionException e) {
            pending.remove(reply.id());
            if (executor == receive) reading = false;
            reply.fail("busy");
        }
    }
    void connect(Request reply) {
        start(send, reply, () -> {
            pipe.connect();
            synchronized (this) { if (!closed) connected = true; }
            return new byte[0];
        });
    }
    synchronized void write(byte[] bytes, Request reply) {
        if (!connected) { reply.fail("disconnected"); return; }
        if (bytes.length == 0 || bytes.length > 65536) { reply.fail("invalid"); return; }
        start(send, reply, () -> {
            OutputStream output = pipe.output();
            output.write(bytes);
            output.flush();
            return new byte[0];
        });
    }
    synchronized void read(int limit, Request reply) {
        if (!connected) { reply.fail("disconnected"); return; }
        if (limit < 1 || limit > 65536) { reply.fail("invalid"); return; }
        if (reading) { reply.fail("busy"); return; }
        reading = true;
        start(receive, reply, () -> {
            byte[] data = new byte[limit];
            int n = pipe.input().read(data);
            if (n < 0) throw new IOException("end of stream");
            return n == limit ? data : Arrays.copyOf(data,n);
        });
    }
    synchronized void cancel(long id) { if (pending.containsKey(id)) close("cancelled"); }
    synchronized void close(String reason) {
        if (closed) return;
        closed = true;
        connected = false;
        send.shutdownNow();
        receive.shutdownNow();
        try { pipe.close(); } catch (IOException | RuntimeException ignored) {}
        for (Request r : pending.values()) r.fail(reason);
        pending.clear();
    }
}
