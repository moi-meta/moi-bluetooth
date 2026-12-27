package org.moi.bluetooth;

import static org.moi.bluetooth.SerialCheck.check;
import org.moi.bluetooth.SerialCheck.Reply;

public final class BondCheck {
    static final class Fake implements Bond.Peer {
        int state = Bond.NONE, starts, removals;
        boolean allowed = true, accepts = true;
        Runnable notify;
        public int state() {
            if (!allowed) throw new SecurityException();
            return state;
        }
        public void watch(Runnable changed) { notify = changed; }
        public boolean start() { starts++; return accepts; }
        public void unwatch() { removals++; }
    }
    public static void main(String[] args) throws Exception {
        Fake device = new Fake();
        Reply reply = new Reply(1);
        Bond bond = new Bond(device,reply);
        bond.begin();
        device.state = Bond.BONDING;
        device.notify.run();
        bond.cancel(2);
        check(bond.pending() && reply.active());
        device.state = Bond.BONDED;
        device.notify.run();
        device.notify.run();
        bond.finish("closed");
        check(((byte[])reply.get()).length == 0 && device.removals == 1);

        Reply existing = new Reply(2);
        new Bond(device,existing).begin();
        check(((byte[])existing.get()).length == 0 && device.starts == 1);
        device.state = Bond.BONDING;
        Reply busy = new Reply(3);
        new Bond(device,busy).begin();
        check("busy".equals(busy.get()) && device.starts == 1);
        for (String reason : new String[]{"cancelled","closed","disconnected","pair-failed","permission-denied"}) {
            Fake peer = new Fake();
            Reply pending = new Reply(4);
            Bond attempt = new Bond(peer,pending);
            attempt.begin();
            if ("cancelled".equals(reason)) attempt.cancel(4);
            else if ("permission-denied".equals(reason)) { peer.allowed = false; peer.notify.run(); }
            else if ("pair-failed".equals(reason)) peer.notify.run();
            else attempt.finish(reason);
            peer.state = Bond.BONDED;
            peer.notify.run();
            check(reason.equals(pending.get()) && peer.removals == 1 && !attempt.pending());
        }
        Fake no = new Fake();
        no.accepts = false;
        Reply refused = new Reply(5);
        new Bond(no,refused).begin();
        check("pair-failed".equals(refused.get()) && no.removals == 1);
        Reply expired = new Reply(6);
        expired.fail("timeout");
        new Bond(no,expired).begin();
        check(no.starts == 1 && "timeout".equals(expired.get()));
        no.allowed = false;
        Reply denied = new Reply(7);
        new Bond(no,denied).begin();
        check("permission-denied".equals(denied.get()) && no.starts == 1);
        System.out.println("PASS bond success, refusal, cancellation, revoked permissions and stale callbacks");
    }
}
