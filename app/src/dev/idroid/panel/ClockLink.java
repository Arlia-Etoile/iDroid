// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import java.io.File;
import java.io.IOException;

/** One session per pair of live native clock endpoints. */
abstract class ClockLink implements Runnable {
    private final File phone, watch;
    volatile boolean stopped;
    private HostSocket phoneLink, watchLink; // guarded by this

    ClockLink(Context c, String path) {
        phone = new File(Device.PHONE.home(c), path);
        watch = new File(Device.WATCH.home(c), path);
    }

    void stop() {
        HostSocket p, w;
        synchronized (this) {
            stopped = true;
            p = phoneLink;
            w = watchLink;
            phoneLink = watchLink = null;
        }
        close(p);
        close(w);
    }

    private static void close(HostSocket s) {
        if (s != null) try { s.close(); } catch (IOException ignored) { }
    }

    static double now() {
        return System.currentTimeMillis() / 1000.0 - 978307200;
    }

    abstract void sync(HostSocket p, HostSocket w) throws IOException, InterruptedException;

    private void link() throws IOException, InterruptedException {
        try (HostSocket p = HostSocket.connect(phone); HostSocket w = HostSocket.connect(watch)) {
            synchronized (this) {
                if (stopped) return;
                phoneLink = p;
                watchLink = w;
            }
            p.setSoTimeout(3000);
            w.setSoTimeout(3000);
            sync(p, w);
        } finally {
            synchronized (this) {
                phoneLink = watchLink = null;
            }
        }
    }

    @Override public void run() {
        try {
            while (!stopped) {
                if (phone.exists() && watch.exists()) {
                    try { link(); } catch (IOException | RuntimeException ignored) {
                        // The app may have exited, leaving its socket behind.
                    }
                }
                Thread.sleep(1000);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
    }
}
