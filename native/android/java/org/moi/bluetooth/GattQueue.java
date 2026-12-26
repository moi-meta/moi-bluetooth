package org.moi.bluetooth;

import java.util.ArrayDeque;
import org.moi.scheme.MoiService.Request;

// All methods run on the host UI thread. Each connection owns a new queue.
// GATT callbacks have no request ID, so never reuse a timed-out transport.
final class GattQueue {
    interface Start { boolean start(); }
    private static final class Job {
        final Request request;
        final String operation;
        final Object target;
        final Start action;
        Job(Request request, String operation, Object target, Start action) {
            this.request = request; this.operation = operation;
            this.target = target; this.action = action;
        }
    }
    private final ArrayDeque<Job> waiting = new ArrayDeque<>();
    private final Runnable disconnect;
    private Job pending;
    private boolean closed;
    GattQueue(Runnable disconnect) { this.disconnect = disconnect; }
    void submit(Request reply, String operation, Object target, Start action) {
        if (closed) { reply.fail("disconnected"); return; }
        if (waiting.size() >= 7) { reply.fail("busy"); return; }
        waiting.add(new Job(reply,operation,target,action));
        advance();
    }
    private void advance() {
        while (!closed && pending == null && !waiting.isEmpty()) {
            Job job = waiting.remove();
            if (!job.request.active()) continue;
            pending = job;
            try {
                if (job.action.start()) return;
                job.request.fail("rejected");
            } catch (SecurityException e) { job.request.fail("permission-denied"); }
              catch (RuntimeException e) { job.request.fail("unavailable"); }
            pending = null;
        }
    }
    boolean finish(String operation, Object target, int status, byte[] result) {
        if (closed || pending == null || !pending.operation.equals(operation) || pending.target != target)
            return false;
        Request reply = pending.request;
        pending = null;
        if (status == 0) reply.succeed(result);
        else reply.fail("gatt-" + status);
        advance();
        return true;
    }
    void cancel(long id) {
        if (pending != null && pending.request.id() == id) close("cancelled");
        else waiting.removeIf(job -> job.request.id() == id);
    }
    void close(String reason) {
        if (closed) return;
        closed = true;
        if (pending != null) pending.request.fail(reason);
        pending = null;
        while (!waiting.isEmpty()) waiting.remove().request.fail(reason);
        disconnect.run();
    }
}
