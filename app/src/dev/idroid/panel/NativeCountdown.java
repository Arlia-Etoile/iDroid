// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import dev.idroid.panel.CountdownPair.Reading;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Observe native timer managers only while both clock endpoints exist. */
final class NativeCountdown extends ClockLink {
    private static final String PATH = "root/private/var/tmp/idroid-countdown.sock";
    private static final long MAGIC = 0x31524454;

    NativeCountdown(Context c) {
        super(c, PATH);
    }

    private static Reading exchange(HostSocket socket, Reading before, Reading desired) throws IOException {
        ByteBuffer b = ByteBuffer.allocate(80).order(ByteOrder.LITTLE_ENDIAN);
        b.putLong(MAGIC);
        if (before != null) {
            b.putLong(before.state).putLong(before.hi).putLong(before.lo)
                    .putDouble(before.value).putDouble(before.duration)
                    .putLong(desired.state == CountdownPair.EMPTY ? CountdownPair.STOP : desired.state)
                    .putDouble(desired.value).putDouble(desired.duration).putDouble(now() + 1);
        }
        socket.getOutputStream().write(b.array());
        readFully(socket, b.array(), TIMEOUT_MS);
        b.rewind();
        if (b.getLong() != MAGIC) throw new IOException("Unexpected countdown reply");
        return new Reading(b.getLong(), b.getLong(), b.getLong(), b.getDouble(), b.getDouble());
    }

    @Override void sync(HostSocket p, HostSocket w) throws IOException, InterruptedException {
        CountdownPair pair = new CountdownPair();
        while (!stopped) {
            long t = android.os.SystemClock.elapsedRealtime();
            Reading a = exchange(p, null, null), b = exchange(w, null, null);
            if (android.os.SystemClock.elapsedRealtime() - t > 1000) {
                android.util.Log.d("iDroid", "Slow countdown read");
                return;
            }
            int target = pair.target(a, b, now());
            if (target >= 0 && !stopped) {
                Reading source = target == 0 ? b : a, before = target == 0 ? a : b;
                Reading reply = exchange(target == 0 ? p : w, before, source);
                boolean accepted = pair.confirm(source, before, reply, target);
                android.util.Log.i("iDroid", "Native countdown " + (accepted ? "confirmed" : "unconfirmed")
                        + " by " + (target == 0 ? "phone" : "watch") + " state=" + reply.state);
            }
            Thread.sleep(500);
        }
    }
}
