// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.SocketTimeoutException;
import java.util.function.IntConsumer;
import java.util.function.LongSupplier;

/** One session per pair of live native clock endpoints. */
abstract class ClockLink implements Runnable {
    static final int TIMEOUT_MS = 3000;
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

    static long deadlineAfter(long nowNs, int timeoutMs) {
        if (timeoutMs <= 0) return nowNs;
        return nowNs + timeoutMs * 1_000_000L;
    }

    static int remainingMs(long deadlineNs, long nowNs) {
        long leftNs = deadlineNs - nowNs;
        if (leftNs <= 0L) return 0;
        long ms = leftNs > Long.MAX_VALUE - 999_999L
                ? Long.MAX_VALUE / 1_000_000L : (leftNs + 999_999L) / 1_000_000L;
        return ms > Integer.MAX_VALUE ? Integer.MAX_VALUE : (int) ms;
    }

    /** Reads exactly dst.length bytes under one shared monotonic deadline. */
    static void readFully(HostSocket socket, byte[] dst, int timeoutMs) throws IOException {
        readFully(socket.getInputStream(), dst, 0, dst.length,
                socket::setSoTimeout, System::nanoTime, timeoutMs);
    }

    static void readFully(InputStream in, byte[] dst, int off, int len,
            IntConsumer setTimeout, LongSupplier nanoTime, int timeoutMs) throws IOException {
        long deadlineNs = deadlineAfter(nanoTime.getAsLong(), timeoutMs);
        int got = 0;
        while (got < len) {
            int left = remainingMs(deadlineNs, nanoTime.getAsLong());
            if (left <= 0) throw new SocketTimeoutException("Timed out reading clock reply");
            setTimeout.accept(left);
            int n = in.read(dst, off + got, len - got);
            if (n < 0) throw new EOFException("Unexpected end of clock stream");
            if (n == 0) throw new IOException("Empty clock read");
            if (remainingMs(deadlineNs, nanoTime.getAsLong()) <= 0) {
                throw new SocketTimeoutException("Timed out reading clock reply");
            }
            got += n;
        }
    }

    abstract void sync(HostSocket p, HostSocket w) throws IOException, InterruptedException;

    private void link() throws IOException, InterruptedException {
        try (HostSocket p = HostSocket.connect(phone); HostSocket w = HostSocket.connect(watch)) {
            synchronized (this) {
                if (stopped) return;
                phoneLink = p;
                watchLink = w;
            }
            p.setSoTimeout(TIMEOUT_MS);
            w.setSoTimeout(TIMEOUT_MS);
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
