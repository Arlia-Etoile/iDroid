// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import dev.idroid.panel.AlarmPair.Change;
import dev.idroid.panel.AlarmPair.Row;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.HashMap;
import java.util.Map;
import java.util.UUID;

final class NativeAlarms extends ClockLink {
    // Require fresh opt-in now that Stop can silence a second alert.
    static final String ENABLED = "companion-alarms-v2";
    private static final long MAGIC = 0x324d4c41;
    private static final int LIMIT = 32;

    NativeAlarms(Context c) {
        super(c, "root/private/var/tmp/idroid-alarm.sock");
    }

    private static Map<UUID, Row> exchange(HostSocket socket, Change change) throws IOException {
        ByteBuffer b = ByteBuffer.allocate(16 + LIMIT * 48).order(ByteOrder.LITTLE_ENDIAN);
        b.putLong(MAGIC);
        if (change != null) {
            b.putLong(change.op).putDouble(now() + 1);
            Row r = change.before;
            if (r != null) {
                b.putLong(r.id.getMostSignificantBits()).putLong(r.id.getLeastSignificantBits())
                        .putLong(r.value).putDouble(r.modified)
                        .putDouble(r.fired).putDouble(r.dismissed);
            }
            b.position(72);
            b.putLong(change.desired == null ? 0 : change.desired.value);
        }
        socket.getOutputStream().write(b.array(), 0, 80);
        readFully(socket, b.array(), TIMEOUT_MS);
        b.rewind();
        if (b.getLong() != MAGIC) throw new IOException("Unexpected alarm reply");
        long count = b.getLong();
        if (count < 0 || count > LIMIT) throw new IOException("Unexpected alarm count");
        Map<UUID, Row> result = new HashMap<>();
        for (int i = 0; i < count; ++i) {
            UUID id = new UUID(b.getLong(), b.getLong());
            Row r = new Row(id, b.getLong(), b.getDouble(), b.getDouble(), b.getDouble());
            if (r.value < -1440 || r.value > 1440 || !Double.isFinite(r.modified)
                    || !Double.isFinite(r.fired) || !Double.isFinite(r.dismissed)
                    || r.fired < 0 || r.dismissed < 0 || (r.fired > 0 && r.value != 0)
                    || (r.dismissed > 0 && (r.fired == 0 || r.dismissed < r.fired))
                    || result.put(id, r) != null) throw new IOException("Invalid alarm");
        }
        return result;
    }

    @Override void sync(HostSocket p, HostSocket w) throws IOException, InterruptedException {
        AlarmPair pair = new AlarmPair();
        while (!stopped) {
            long start = android.os.SystemClock.elapsedRealtime();
            Map<UUID, Row> phone = exchange(p, null), watch = exchange(w, null);
            Change c = pair.next(phone, watch, now());
            if (c != null) {
                if (c.op == AlarmPair.REMOVE) Thread.sleep(300);
                if (!AlarmPair.same(c.toWatch ? phone : watch, exchange(c.toWatch ? p : w, null))
                        || android.os.SystemClock.elapsedRealtime() - start > 1000 || stopped) return;
                boolean ok = pair.confirm(c, exchange(c.toWatch ? w : p, c));
                android.util.Log.i("iDroid", "Native alarm " + (ok ? "confirmed" : "unconfirmed")
                        + " by " + (c.toWatch ? "watch" : "phone") + " op=" + c.op);
                if (!ok) return;
            }
            Thread.sleep(750);
        }
    }
}
