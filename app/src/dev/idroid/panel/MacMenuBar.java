// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;
import android.view.MotionEvent;

import java.io.EOFException;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InterruptedIOException;
import java.net.SocketTimeoutException;
import java.util.concurrent.Executor;
import java.util.concurrent.Executors;
import java.util.function.Consumer;
import java.util.function.IntSupplier;

/** macOS 26B131 handles direct taps in open menus, but not on their titles. */
final class MacMenuBar {
    interface Pointer {
        void send(long nanos, int buttons, int flags, float x, float y);
    }

    private static final Executor worker = Executors.newSingleThreadExecutor();
    private static final int TIMEOUT_MS = 250;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Runnable timeout = this::restore;
    private final int slop;
    private final Consumer<MotionEvent> direct;
    private final Executor executor;
    private final IntSupplier query;
    private MotionEvent down, up;
    private Pointer link;
    private float x, y;
    private volatile int generation;
    private boolean edge, checking, visible;

    MacMenuBar(File home, int slop, Consumer<MotionEvent> direct) {
        this(slop, direct, worker, () -> height(home));
    }

    MacMenuBar(int slop, Consumer<MotionEvent> direct, Executor executor, IntSupplier query) {
        this.slop = slop;
        this.direct = direct;
        this.executor = executor;
        this.query = query;
    }

    // Only a single, short tap near the top can become a menu click. Ask
    // Aqua for the actual bounds (including HiDPI) off the input thread.
    boolean begin(MotionEvent e, RectF screen, PanelLink target) {
        return begin(e, screen, (Pointer) target::pointer);
    }

    boolean begin(MotionEvent e, RectF screen, Pointer target) {
        restore();
        if (!screen.contains(e.getX(), e.getY())) return false;
        y = (e.getY() - screen.top) / screen.height();
        if (y > 0.1f) return false;
        x = (e.getX() - screen.left) / screen.width();
        edge = e.getY() - screen.top <= slop;
        link = target;
        down = MotionEvent.obtain(e);
        ui.postDelayed(timeout, TIMEOUT_MS);
        checking = true;
        final int gen = ++generation;
        executor.execute(() -> {
            if (gen != generation) return;
            int height = query.getAsInt();
            if (gen != generation) return;
            ui.post(() -> {
                if (gen != generation || down == null) return;
                checking = false;
                visible = height > 0;
                boolean hit = visible ? y * 65535 < height : height == 0 && edge;
                if (!hit) restore();
                else if (up != null) finish();
            });
        });
        return true;
    }

    interface DeadlineIo {
        long nanoTime();
        /** Returns >0 when ready, 0 on timeout, or -1 on EINTR. */
        int poll(boolean writable, int timeoutMs) throws IOException;
        /** Returns >0 bytes written, or 0 on EAGAIN/EINTR. */
        int write(byte[] buf, int off, int len) throws IOException;
        /** Returns >0 bytes read, 0 on EOF, or -1 on EAGAIN/EINTR. */
        int read(byte[] buf, int off, int len) throws IOException;
    }

    static long deadlineAfter(long nowNs, long budgetMs) {
        if (budgetMs <= 0L) return nowNs;
        long budgetNs = budgetMs >= Long.MAX_VALUE / 1_000_000L
                ? Long.MAX_VALUE : budgetMs * 1_000_000L;
        return nowNs + budgetNs;
    }

    static int remainingMs(long deadlineNs, long nowNs) {
        long leftNs = deadlineNs - nowNs;
        if (leftNs <= 0L) return 0;
        long ms = leftNs > Long.MAX_VALUE - 999_999L
                ? Long.MAX_VALUE / 1_000_000L : (leftNs + 999_999L) / 1_000_000L;
        return ms > Integer.MAX_VALUE ? Integer.MAX_VALUE : (int) ms;
    }

    static int readHeight(DeadlineIo io, long budgetMs) throws IOException {
        long deadlineNs = deadlineAfter(io.nanoTime(), budgetMs);
        byte[] req = {'M'};
        int sent = 0;
        while (sent < req.length) {
            if (remainingMs(deadlineNs, io.nanoTime()) <= 0) throw new SocketTimeoutException();
            int n = io.write(req, sent, req.length - sent);
            if (n > 0) {
                sent += n;
                continue;
            }
            int waitMs = remainingMs(deadlineNs, io.nanoTime());
            if (waitMs <= 0) throw new SocketTimeoutException();
            if (io.poll(true, waitMs) == 0) throw new SocketTimeoutException();
        }
        byte[] reply = new byte[2];
        int got = 0;
        while (got < reply.length) {
            if (remainingMs(deadlineNs, io.nanoTime()) <= 0) throw new SocketTimeoutException();
            int n = io.read(reply, got, reply.length - got);
            if (n > 0) {
                got += n;
                continue;
            }
            if (n == 0) throw new EOFException();
            int waitMs = remainingMs(deadlineNs, io.nanoTime());
            if (waitMs <= 0) throw new SocketTimeoutException();
            if (io.poll(false, waitMs) == 0) throw new SocketTimeoutException();
        }
        return ((reply[0] & 0xff) << 8) | (reply[1] & 0xff);
    }

    static int readHeight(FileDescriptor fd, long budgetMs) throws IOException {
        int oldFlags;
        try {
            oldFlags = Os.fcntlInt(fd, OsConstants.F_GETFL, 0);
        } catch (ErrnoException e) {
            throw new IOException(e);
        }
        boolean restore = (oldFlags & OsConstants.O_NONBLOCK) == 0;
        if (restore) {
            try {
                Os.fcntlInt(fd, OsConstants.F_SETFL, oldFlags | OsConstants.O_NONBLOCK);
            } catch (ErrnoException e) {
                throw new IOException(e);
            }
        }
        try {
            return readHeight(new FdDeadlineIo(fd), budgetMs);
        } finally {
            if (restore) {
                try {
                    Os.fcntlInt(fd, OsConstants.F_SETFL, oldFlags);
                } catch (ErrnoException ignored) {
                    // Best-effort restore before caller closes the socket.
                }
            }
        }
    }

    private static final class FdDeadlineIo implements DeadlineIo {
        private final FileDescriptor fd;
        private final StructPollfd[] fds;

        FdDeadlineIo(FileDescriptor fd) {
            this.fd = fd;
            StructPollfd p = new StructPollfd();
            p.fd = fd;
            this.fds = new StructPollfd[]{p};
        }

        @Override
        public long nanoTime() {
            return System.nanoTime();
        }

        @Override
        public int poll(boolean writable, int timeoutMs) throws IOException {
            fds[0].events = (short) (writable ? OsConstants.POLLOUT : OsConstants.POLLIN);
            fds[0].revents = 0;
            try {
                return Os.poll(fds, timeoutMs);
            } catch (ErrnoException e) {
                if (e.errno == OsConstants.EINTR) return -1;
                throw new IOException(e);
            }
        }

        @Override
        public int write(byte[] buf, int off, int len) throws IOException {
            try {
                int n = Os.write(fd, buf, off, len);
                if (n <= 0) throw new IOException("Short write on menu bar query");
                return n;
            } catch (ErrnoException e) {
                // EWOULDBLOCK equals EAGAIN on Linux/Android.
                if (e.errno == OsConstants.EINTR || e.errno == OsConstants.EAGAIN) return 0;
                throw new IOException(e);
            } catch (InterruptedIOException e) {
                return 0;
            }
        }

        @Override
        public int read(byte[] buf, int off, int len) throws IOException {
            try {
                return Os.read(fd, buf, off, len);
            } catch (ErrnoException e) {
                // EWOULDBLOCK equals EAGAIN on Linux/Android.
                if (e.errno == OsConstants.EINTR || e.errno == OsConstants.EAGAIN) return -1;
                throw new IOException(e);
            } catch (InterruptedIOException e) {
                return -1;
            }
        }
    }

    private static int height(File home) {
        try (HostSocket socket = MacInputSource.connect(home)) {
            return readHeight(socket.getFileDescriptor(), TIMEOUT_MS);
        } catch (IOException ignored) {
            return -1; // Not logged in yet, an older guest, or no reply.
        }
    }

    boolean follow(MotionEvent e) {
        if (down == null) return false;
        int action = e.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL ||
                (action == MotionEvent.ACTION_UP && (e.getFlags() & MotionEvent.FLAG_CANCELED) != 0)) {
            cancel();
            return true;
        }
        if (!stillTap(e)) {
            restore(); // Let the digitizer see the original down before a drag or pinch.
            return false;
        }
        if (action == MotionEvent.ACTION_UP) {
            up = MotionEvent.obtain(e);
            if (!checking) finish();
        }
        return true;
    }

    private boolean stillTap(MotionEvent e) {
        if (e.getPointerCount() != 1 || e.getEventTime() - down.getEventTime() > TIMEOUT_MS) return false;
        // A drag may cross the threshold and return within a single frame.
        int n = e.getHistorySize();
        for (int i = 0; i <= n; ++i) {
            float dx = (i == n ? e.getX() : e.getHistoricalX(i)) - down.getX();
            float dy = (i == n ? e.getY() : e.getHistoricalY(i)) - down.getY();
            if (dx * dx + dy * dy > slop * slop) return false;
        }
        return true;
    }

    private void finish() {
        // At the hidden edge only hover. Pressing there would click the
        // full-screen app underneath before the menu bar slides into view.
        long start = PanelView.timeOf(down);
        link.send(start, 0, PanelLink.POINTER_ABSOLUTE, x, visible ? y : 0f);
        if (visible) {
            link.send(start, 1, PanelLink.POINTER_ABSOLUTE, x, y);
            link.send(PanelView.timeOf(up), 0, PanelLink.POINTER_ABSOLUTE, x, y);
        }
        cancel();
    }

    void restore() {
        if (down == null) return;
        direct.accept(down);
        if (up != null) direct.accept(up);
        cancel();
    }

    void cancel() {
        if (down == null) return;
        ++generation;
        checking = false;
        ui.removeCallbacks(timeout);
        down.recycle();
        if (up != null) up.recycle();
        down = up = null;
        link = null;
    }
}
