package org.moi.bluetooth;

import org.moi.scheme.MoiService.Request;

// One observer per attempt, confined to the Android main looper. The system
// owns the bond and consent UI. Cancelling our wait must never unpair a peer.
final class Bond {
    interface Peer {
        int state();
        void watch(Runnable changed);
        boolean start();
        void unwatch();
    }
    static final int NONE = 10, BONDING = 11, BONDED = 12;
    private final Peer peer;
    private final Request reply;
    private boolean watching, finished;

    Bond(Peer peer, Request reply) {
        this.peer = peer;
        this.reply = reply;
    }
    boolean pending() { return !finished; }

    void begin() {
        try {
            int state = peer.state();
            if (state == BONDED) { finish(null); return; }
            if (state != NONE) { finish("busy"); return; }
            if (!reply.active()) { finish("cancelled"); return; }
            peer.watch(this::changed);
            watching = true;
            if (!peer.start()) finish("pair-failed");
        } catch (SecurityException e) { finish("permission-denied"); }
          catch (RuntimeException e) { finish("unavailable"); }
    }
    private void changed() {
        if (finished) return;
        try {
            // Re-read the selected peer, never trust state in a broadcast.
            int state = peer.state();
            if (state == BONDED) finish(null);
            else if (state == NONE) finish("pair-failed");
        } catch (SecurityException e) { finish("permission-denied"); }
          catch (RuntimeException e) { finish("unavailable"); }
    }
    void cancel(long token) {
        if (reply.id() == token) finish("cancelled");
    }
    void finish(String failure) {
        if (finished) return;
        finished = true;
        if (watching) peer.unwatch();
        if (!reply.active()) return;
        if (failure == null) reply.succeed(new byte[0]);
        else reply.fail(failure);
    }
}
