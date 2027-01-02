// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.widget.Toast;

import java.io.EOFException;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.function.Consumer;
import java.util.function.IntConsumer;
import java.util.function.LongSupplier;

/** User-initiated text transfers only. Never reads a URI, listens or runs in the background. */
final class GuestClipboard {
    // 只在主线程处理用户主动发起的请求。外部 Intent 不能发起读取。
    private static final Handler ui = new Handler(Looper.getMainLooper());
    private static boolean busy;
    private static long expiresAt;
    private static Consumer<MainActivity> pending;
    private static final Runnable expire = () -> {
        pending = null;
        busy = false;
    };
    // iOS uses one direction/status byte and an eight-byte request identifier.
    private static final int HEADER = 9, LIMIT = 4096;
    // The Mac stream has a 16-bit byte count. Reserve 0xffff for oversized text.
    private static final int MAC_LIMIT = 65534;
    private static final int MAC_TIMEOUT_MS = 3000;
    private static final byte WAKE_OPEN = 'C', WAKE_RESTORE = 'c';

    static void menu(Activity a) {
        String[] items = {a.getString(R.string.clip_send), a.getString(R.string.clip_get),
                a.getString(R.string.share_install)};
        Dialogs.builder(a).setTitle(R.string.clip_title)
                .setItems(items, (dialog, i) -> {
                    if (i == 2) Installer.manageHelper(a, Device.current(a));
                    else copy(a, i == 0);
                }).show();
    }

    static void macMenu(MainActivity a) {
        String[] items = {a.getString(R.string.clip_send_mac), a.getString(R.string.clip_get_mac)};
        Dialogs.builder(a).setTitle(R.string.clip_title).setItems(items, (dialog, i) -> {
            if (busy) return;
            busy = true;
            // Wait for the key bar's window to regain focus after the dialog.
            whenFocused(panel -> {
                if (panel != a || Device.current(panel) != Device.MAC) busy = false;
                else transfer(panel, i == 0, Device.MAC);
            });
            if (a.hasWindowFocus()) onPanelFocus(a);
        }).show();
    }

    private static void whenFocused(Consumer<MainActivity> action) {
        expiresAt = SystemClock.elapsedRealtime() + 15000;
        pending = action;
        ui.postDelayed(expire, 15000);
    }

    static void onPanelFocus(MainActivity panel) {
        if (pending == null || panel.isFinishing() || panel.isDestroyed()) return;
        Consumer<MainActivity> action = pending;
        pending = null;
        ui.removeCallbacks(expire);
        // Handler delays exclude deep sleep, so recheck before touching the clipboard.
        if (SystemClock.elapsedRealtime() >= expiresAt) {
            busy = false;
            return;
        }
        action.accept(panel);
    }

    static void copy(Activity a, boolean toGuest) {
        if (busy) return;
        busy = true;
        // The iOS device the app is now (the iPhone, or an iPhone Duo): its guest's home is the one
        // asked, and the text it answers is kept only while the app is still that device.
        Device device = Device.current(a);
        if (toGuest) {
            transfer(a, true, device);
            return;
        }
        // 设置快捷方式使用独立任务。先展示客体，让用户确认 iOS 粘贴提示。
        whenFocused(panel -> {
            if (Device.current(panel) != device) busy = false;
            else transfer(panel, false, device);
        });
        if (a instanceof MainActivity) {
            if (a.hasWindowFocus()) onPanelFocus((MainActivity) a);
        } else {
            a.startActivity(new Intent(a, MainActivity.class).addFlags(
                    Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP |
                    Intent.FLAG_ACTIVITY_SINGLE_TOP));
        }
    }

    private static void transfer(Activity a, boolean toGuest, Device device) {
        if (Device.current(a) != device) {
            busy = false;
            return;
        }
        boolean mac = device == Device.MAC;
        ClipboardManager manager = a.getSystemService(ClipboardManager.class);
        CharSequence content = null;
        if (toGuest) {
            ClipData clip = manager.getPrimaryClip();
            if (clip != null && clip.getItemCount() > 0) content = clip.getItemAt(0).getText();
            if (content == null || content.length() == 0) {
                busy = false;
                Toast.makeText(a, R.string.clip_failed, Toast.LENGTH_SHORT).show();
                return;
            }
        }
        String text = content == null ? "" : content.toString();
        File home = device.home(a);
        new Thread(() -> {
            byte[] reply = new byte[mac ? HEADER + MAC_LIMIT : LIMIT];
            int result;
            try { result = mac ? exchangeMac(home, text, reply) : launch(a, home, text, reply); }
            catch (IOException | ErrnoException ex) { result = 0; }
            final int count = result;
            ui.post(() -> {
                if (!toGuest && count > HEADER) {
                    whenFocused(panel -> {
                        busy = false;
                        if (Device.current(panel) != device || (mac && panel != a)) return;
                        panel.getSystemService(ClipboardManager.class).setPrimaryClip(
                                ClipData.newPlainText(mac ? "macOS" : "iOS", new String(reply, HEADER,
                                        count - HEADER, StandardCharsets.UTF_8)));
                        Toast.makeText(panel, R.string.clip_ok, Toast.LENGTH_SHORT).show();
                    });
                    if (a.hasWindowFocus()) onPanelFocus((MainActivity) a);
                    return;
                }
                busy = false;
                if (a.isDestroyed() || a.isFinishing() || !a.hasWindowFocus()) return;
                int tooLong = mac ? R.string.clip_long_mac : R.string.clip_long;
                Toast.makeText(a, count < 0 ? tooLong : count == 0 ? R.string.clip_failed :
                        R.string.clip_ok, Toast.LENGTH_SHORT).show();
            });
        }, "Clipboard transfer").start();
    }

    // One explicit copy per connection. Unsigned big-endian UTF-8 length,
    // with 0 for unavailable and 0xffff for too long. No clipboard polling.
    static int exchangeMac(File home, String text, byte[] reply) throws IOException {
        if (text.length() > MAC_LIMIT) return -1;
        if (!StandardCharsets.UTF_8.newEncoder().canEncode(text)) return 0;
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        if (bytes.length > MAC_LIMIT) return -1;
        try (HostSocket socket = MacInputSource.connect(home)) {
            return exchangeMacStream(socket.getInputStream(), socket.getOutputStream(),
                    bytes, reply, socket::setSoTimeout, System::nanoTime, MAC_TIMEOUT_MS);
        }
    }

    static int exchangeMacStream(InputStream input, OutputStream output, byte[] bytes, byte[] reply,
            IntConsumer setTimeout, LongSupplier nanoTime, int timeoutMs) throws IOException {
        if (bytes.length > MAC_LIMIT) return -1;
        boolean get = bytes.length == 0;
        long deadlineNs = deadlineAfter(nanoTime.getAsLong(), timeoutMs);
        applyTimeout(deadlineNs, setTimeout, nanoTime);
        if (get) output.write('G');
        else output.write(ByteBuffer.allocate(3 + bytes.length)
                .put((byte) 'P').putShort((short) bytes.length).put(bytes).array());
        byte[] lenBuf = new byte[2];
        readFully(input, lenBuf, 0, 2, deadlineNs, setTimeout, nanoTime);
        int len = ((lenBuf[0] & 0xff) << 8) | (lenBuf[1] & 0xff);
        if (len == 0) return 0;
        if (len > MAC_LIMIT) return -1;
        if (!get) return len == bytes.length ? 1 : 0;
        if (len > reply.length - HEADER) return -1;
        readFully(input, reply, HEADER, len, deadlineNs, setTimeout, nanoTime);
        StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(reply, HEADER, len));
        return HEADER + len;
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

    private static void applyTimeout(long deadlineNs, IntConsumer setTimeout,
            LongSupplier nanoTime) throws SocketTimeoutException {
        int left = remainingMs(deadlineNs, nanoTime.getAsLong());
        if (left <= 0) throw new SocketTimeoutException("Timed out waiting for macOS clipboard");
        setTimeout.accept(left);
    }

    private static void readFully(InputStream in, byte[] dst, int off, int len,
            long deadlineNs, IntConsumer setTimeout, LongSupplier nanoTime) throws IOException {
        int got = 0;
        while (got < len) {
            applyTimeout(deadlineNs, setTimeout, nanoTime);
            int n = in.read(dst, off + got, len - got);
            if (n < 0) throw new EOFException("Unexpected end of clipboard stream");
            if (n == 0) throw new IOException("Empty clipboard read");
            if (remainingMs(deadlineNs, nanoTime.getAsLong()) <= 0) {
                throw new SocketTimeoutException("Timed out waiting for macOS clipboard");
            }
            got += n;
        }
    }

    private static int launch(Activity a, File home, String text, byte[] reply) throws IOException, ErrnoException {
        if (text.getBytes(StandardCharsets.UTF_8).length > LIMIT - HEADER) return -1;
        File inbox = new InstallJobs(home).inbox;
        File selected = new File(inbox, ".clipboard-client");
        java.nio.file.Files.deleteIfExists(selected.toPath());
        wake(inbox, WAKE_OPEN);
        try {
            File apps = new File(home, "root/private/var/mobile/Containers/Data/Application").getCanonicalFile();
            long end = SystemClock.elapsedRealtime() + 12000;
            while (SystemClock.elapsedRealtime() < end) {
                SystemClock.sleep(240);
                if (a.isDestroyed() || a.isFinishing()) return 0;
                File dir = InstallJobs.clipboardCache(apps, selected);
                if (dir == null || !new File(dir, "idroid-clip-in").exists()) continue;
                try {
                    int n = exchange(dir, text, reply);
                    if (n != -2) return n;
                } catch (ErrnoException e) {
                    if (e.errno != OsConstants.ENXIO && e.errno != OsConstants.ENOENT) throw e;
                }
            }
            return 0;
        } finally {
            // Return iOS to whichever app or Home Screen was active before the clipboard
            // helper came forward, instead of leaving iDroid Assistant's installer view open.
            try { wake(inbox, WAKE_RESTORE); }
            catch (IOException | ErrnoException ignored) { }
        }
    }

    private static void wake(File inbox, byte command) throws ErrnoException, IOException {
        FileDescriptor fd = pipe(inbox, ".wake", OsConstants.O_WRONLY);
        try { writeAll(fd, new byte[]{command}); }
        finally { Os.close(fd); }
    }

    private static boolean writeAll(FileDescriptor fd, byte[] data)
            throws ErrnoException, java.io.InterruptedIOException {
        int off = 0;
        while (off < data.length) {
            try {
                int n = Os.write(fd, data, off, data.length - off);
                if (n <= 0) return false;
                off += n;
            } catch (ErrnoException e) {
                if (e.errno != OsConstants.EINTR) throw e;
            }
        }
        return true;
    }

    private static FileDescriptor pipe(File dir, String name, int mode) throws ErrnoException, IOException {
        FileDescriptor fd = Os.open(new File(dir, name).getPath(),
                mode | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW | OsConstants.O_CLOEXEC, 0);
        if (OsConstants.S_ISFIFO(Os.fstat(fd).st_mode)) return fd;
        Os.close(fd);
        throw new IOException();
    }

    private static int exchange(File dir, String text, byte[] reply) throws IOException, ErrnoException {
        byte[] bytes = text.getBytes(StandardCharsets.UTF_8);
        if (bytes.length > LIMIT - HEADER) return -1;
        long token = new SecureRandom().nextLong();
        byte[] packet = ByteBuffer.allocate(HEADER + bytes.length)
                .put((byte)(bytes.length == 0 ? 'R' : 'W')).putLong(token).put(bytes).array();
        FileDescriptor input = pipe(dir, "idroid-clip-out", OsConstants.O_RDONLY);
        try {
            FileDescriptor output = pipe(dir, "idroid-clip-in", OsConstants.O_WRONLY);
            try {
                if (!writeAll(output, packet)) return 0;
            } finally { Os.close(output); }
            long deadline = SystemClock.elapsedRealtime() + 15000;
            while (SystemClock.elapsedRealtime() < deadline) {
                SystemClock.sleep(40);
                try {
                    int n = Os.read(input, reply, 0, reply.length);
                    if (n >= HEADER && ByteBuffer.wrap(reply).getLong(1) == token)
                        return reply[0] == 1 ? n : reply[0] == 2 ? -1 : reply[0] == 3 ? -2 : 0;
                } catch (ErrnoException e) {
                    if (e.errno != OsConstants.EAGAIN && e.errno != OsConstants.EINTR) throw e;
                }
            }
            return 0;
        } finally { Os.close(input); }
    }
}
