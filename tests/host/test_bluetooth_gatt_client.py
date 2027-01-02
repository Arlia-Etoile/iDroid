# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify BluetoothGattClient retries EINTR with the remaining deadline."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.bluetooth.BluetoothDevice": """
        public static final int TRANSPORT_LE = 2;
        public BluetoothGatt connectGatt(android.content.Context ctx, boolean autoConnect,
                                         BluetoothGattCallback cb, int transport) {
            BluetoothGatt g = new BluetoothGatt(this, cb);
            BluetoothGatt.last = g;
            return g;
        }
    """,
    "android.bluetooth.BluetoothGatt": """
        public static final int GATT_SUCCESS = 0;
        public static BluetoothGatt last;
        public final BluetoothDevice device;
        public final BluetoothGattCallback cb;
        public int closeCalls;
        public java.util.List<BluetoothGattService> services = new java.util.ArrayList<>();
        public BluetoothGatt(BluetoothDevice device, BluetoothGattCallback cb) {
            this.device = device;
            this.cb = cb;
        }
        public BluetoothDevice getDevice() { return device; }
        public java.util.List<BluetoothGattService> getServices() { return services; }
        public boolean discoverServices() { return true; }
        public boolean readCharacteristic(BluetoothGattCharacteristic c) { return true; }
        public boolean writeCharacteristic(BluetoothGattCharacteristic c) { return true; }
        public int writeCharacteristic(BluetoothGattCharacteristic c, byte[] v, int t) { return 0; }
        public boolean setCharacteristicNotification(BluetoothGattCharacteristic c, boolean e) { return true; }
        public boolean writeDescriptor(BluetoothGattDescriptor d) { return true; }
        public int writeDescriptor(BluetoothGattDescriptor d, byte[] v) { return 0; }
        public void close() { closeCalls++; }
    """,
    "android.bluetooth.BluetoothGattCallback": """
        public void onConnectionStateChange(BluetoothGatt g, int status, int state) {}
        public void onServicesDiscovered(BluetoothGatt g, int status) {}
        public void onServiceChanged(BluetoothGatt g) {}
        public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] v, int s) {}
        public void onCharacteristicRead(BluetoothGatt g, BluetoothGattCharacteristic c, int s) {}
        public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int s) {}
        public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor d, int s) {}
        public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] v) {}
        public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c) {}
    """,
    "android.bluetooth.BluetoothGattCharacteristic": """
        public static final int WRITE_TYPE_DEFAULT = 2;
        public java.util.UUID uuid;
        public int properties;
        public BluetoothGattDescriptor ccc;
        public BluetoothGattCharacteristic(java.util.UUID uuid, int properties) {
            this.uuid = uuid;
            this.properties = properties;
        }
        public java.util.UUID getUuid() { return uuid; }
        public int getProperties() { return properties; }
        public BluetoothGattDescriptor getDescriptor(java.util.UUID u) { return ccc; }
        public void setWriteType(int t) {}
        public boolean setValue(byte[] v) { return true; }
        public byte[] getValue() { return null; }
    """,
    "android.bluetooth.BluetoothGattDescriptor": """
        public java.util.UUID uuid;
        public BluetoothGattCharacteristic ch;
        public BluetoothGattDescriptor(java.util.UUID uuid, BluetoothGattCharacteristic ch) {
            this.uuid = uuid;
            this.ch = ch;
        }
        public java.util.UUID getUuid() { return uuid; }
        public BluetoothGattCharacteristic getCharacteristic() { return ch; }
        public boolean setValue(byte[] v) { return true; }
    """,
    "android.bluetooth.BluetoothGattService": """
        public static final int SERVICE_TYPE_PRIMARY = 0;
        public java.util.UUID uuid;
        public java.util.List<BluetoothGattCharacteristic> chars = new java.util.ArrayList<>();
        public BluetoothGattService(java.util.UUID uuid) { this.uuid = uuid; }
        public int getType() { return SERVICE_TYPE_PRIMARY; }
        public java.util.UUID getUuid() { return uuid; }
        public java.util.List<BluetoothGattCharacteristic> getCharacteristics() { return chars; }
    """,
    "android.bluetooth.BluetoothManager": """
        public java.util.List<BluetoothDevice> getConnectedDevices(int profile) {
            return java.util.Collections.emptyList();
        }
    """,
    "android.bluetooth.BluetoothProfile": """
        public static final int GATT = 7;
        public static final int GATT_SERVER = 8;
        public static final int STATE_CONNECTED = 2;
    """,
    "android.content.Context": """
        public static android.bluetooth.BluetoothManager manager = new android.bluetooth.BluetoothManager();
        @SuppressWarnings("unchecked")
        public <T> T getSystemService(Class<T> c) {
            return c == android.bluetooth.BluetoothManager.class ? (T) manager : null;
        }
    """,
    "android.os.Build": """
        public static class VERSION {
            public static int SDK_INT = 33;
        }
    """,
    "android.os.ParcelUuid": """
        private final java.util.UUID uuid;
        public ParcelUuid(java.util.UUID uuid) { this.uuid = uuid; }
        @Override public boolean equals(Object o) {
            return (o instanceof ParcelUuid) && uuid.equals(((ParcelUuid) o).uuid);
        }
        @Override public int hashCode() { return uuid.hashCode(); }
    """,
    "android.os.SystemClock": """
        public static long nowMs;
        public static long elapsedRealtime() { return nowMs; }
    """,
    "android.system.ErrnoException": """
        public final int errno;
        public ErrnoException(String fn, int errno) { super(fn + ":" + errno); this.errno = errno; }
    """,
    "android.system.OsConstants": """
        public static final int EINTR = 4;
        public static final int ECONNRESET = 104;
    """,
    "android.system.StructPollfd": """
        public java.io.FileDescriptor fd;
        public short events;
        public short revents;
    """,
    "android.system.Os": """
        public interface Handler {
            int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException;
            int read(java.io.FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException;
            int write(java.io.FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException;
        }
        public static Handler handler;
        public static int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
            return handler.poll(fds, timeoutMs);
        }
        public static int read(java.io.FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException {
            return handler.read(fd, buf, off, len);
        }
        public static int write(java.io.FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException {
            return handler.write(fd, buf, off, len);
        }
    """,
    "dev.idroid.panel.Kernel": """
        static int generation() { return 1; }
    """,
    "dev.idroid.panel.BluetoothLink": """
        static int shutdownCalls;
        static boolean permitted(android.content.Context c) { return true; }
        static void shutdown(java.io.FileDescriptor fd) { shutdownCalls++; }
    """,
}

TEST_SRC = """// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattService;
import android.content.Context;
import android.os.ParcelUuid;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;

import java.io.FileDescriptor;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.UUID;

public final class BluetoothGattClientTest {
    private static final UUID SERVICE = UUID.fromString("0000180d-0000-1000-8000-00805f9b34fb");
    private static final UUID CHAR = UUID.fromString("00002a37-0000-1000-8000-00805f9b34fb");

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void prepareReady(BluetoothGattClient client) {
        BluetoothGatt g = BluetoothGatt.last;
        BluetoothGattService svc = new BluetoothGattService(SERVICE);
        svc.chars.add(new BluetoothGattCharacteristic(CHAR, BluetoothAttributes.READ));
        g.services.add(svc);
        client.onServicesDiscovered(g, BluetoothGatt.GATT_SUCCESS);
    }

    private static void testInitialPollRetriesEintr() throws Exception {
        SystemClock.nowMs = 1000;
        BluetoothLink.shutdownCalls = 0;
        final int[] pollStep = {0};
        final BluetoothGattClient client = new BluetoothGattClient(
                new FileDescriptor(), Collections.singletonList(new ParcelUuid(SERVICE)));
        Os.handler = new Os.Handler() {
            @Override public int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
                int step = pollStep[0]++;
                if (step == 0) {
                    check(timeoutMs == 0, "expected immediate poll, got " + timeoutMs);
                    throw new ErrnoException("poll", OsConstants.EINTR);
                }
                if (step == 1) {
                    check(timeoutMs == 0, "expected retry immediate poll, got " + timeoutMs);
                    return 0;
                }
                return 0;
            }
            @Override public int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                throw new AssertionError("unexpected read");
            }
            @Override public int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                return len;
            }
        };
        // Stop on the loop poll by advancing clock past deadline once connected.
        final Os.Handler base = Os.handler;
        Os.handler = new Os.Handler() {
            @Override public int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
                int r = base.poll(fds, timeoutMs);
                if (timeoutMs > 0) SystemClock.nowMs = 35_000;
                return r;
            }
            @Override public int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException {
                return base.read(fd, buf, off, len);
            }
            @Override public int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException {
                return base.write(fd, buf, off, len);
            }
        };
        client.run(new Context(), new BluetoothDevice(), new StructPollfd[]{new StructPollfd()});
        check(BluetoothGatt.last != null && BluetoothGatt.last.closeCalls == 1,
                "expected connectGatt after EINTR on initial poll");
        check(pollStep[0] == 3, "expected 2 initial polls + 1 loop poll, got " + pollStep[0]);
    }

    private static void testLoopPollAndReadAndWriteRetryEintr() throws Exception {
        SystemClock.nowMs = 5000;
        BluetoothLink.shutdownCalls = 0;
        final List<Integer> timeouts = new ArrayList<>();
        final List<byte[]> written = new ArrayList<>();
        final int[] pollStep = {0};
        final int[] readStep = {0};
        final int[] writeStep = {0};
        final BluetoothGattClient client = new BluetoothGattClient(
                new FileDescriptor(), Collections.singletonList(new ParcelUuid(SERVICE)));
        Os.handler = new Os.Handler() {
            @Override public int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
                int step = pollStep[0]++;
                if (step == 0) return 0; // initial poll
                timeouts.add(timeoutMs);
                if (step == 1) {
                    prepareReady(client);
                    SystemClock.nowMs += 2500;
                    throw new ErrnoException("poll", OsConstants.EINTR);
                }
                if (step == 2) {
                    check(timeoutMs == 57_500, "expected remaining deadline 57500, got " + timeoutMs);
                    return 1;
                }
                if (step == 3) {
                    SystemClock.nowMs += 1000;
                    return 1;
                }
                if (step == 4) {
                    SystemClock.nowMs += 60_000;
                    throw new ErrnoException("poll", OsConstants.EINTR);
                }
                throw new AssertionError("poll should stop once deadline expires: step=" + step);
            }
            @Override public int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                int step = readStep[0]++;
                if (step == 0) throw new ErrnoException("read", OsConstants.EINTR);
                if (step == 1) {
                    // ATT Exchange MTU Request (op 2, mtu 23)
                    buf[off] = 2;
                    buf[off + 1] = 23;
                    buf[off + 2] = 0;
                    return 3;
                }
                throw new AssertionError("unexpected read step " + step);
            }
            @Override public int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                int step = writeStep[0]++;
                if (step == 0) throw new ErrnoException("write", OsConstants.EINTR); // ready 'Y'
                byte[] copy = new byte[len];
                System.arraycopy(buf, off, copy, 0, len);
                written.add(copy);
                return len;
            }
        };
        client.run(new Context(), new BluetoothDevice(), new StructPollfd[]{new StructPollfd()});
        check(BluetoothLink.shutdownCalls == 0, "EINTR should not call BluetoothLink.shutdown");
        check(readStep[0] == 2, "expected read retry after EINTR, got " + readStep[0]);
        check(writeStep[0] == 3, "expected write retry + MTU reply, got " + writeStep[0]);
        check(written.size() == 2 && written.get(0)[0] == 'Y', "missing ready byte after write EINTR");
        check(written.get(1).length == 3 && written.get(1)[0] == 3 && written.get(1)[1] == 23,
                "missing ATT MTU response after read EINTR");
        check(timeouts.size() == 4, "expected 4 loop polls, got " + timeouts.size());
    }

    private static void testNonEintrReadAndWriteStillStop() throws Exception {
        SystemClock.nowMs = 1000;
        BluetoothLink.shutdownCalls = 0;
        final BluetoothGattClient client = new BluetoothGattClient(
                new FileDescriptor(), Collections.singletonList(new ParcelUuid(SERVICE)));
        final int[] pollStep = {0};
        Os.handler = new Os.Handler() {
            @Override public int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
                return pollStep[0]++ == 0 ? 0 : 1;
            }
            @Override public int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                throw new ErrnoException("read", OsConstants.ECONNRESET);
            }
            @Override public int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                throw new ErrnoException("write", OsConstants.ECONNRESET);
            }
        };
        boolean threw = false;
        try {
            client.run(new Context(), new BluetoothDevice(), new StructPollfd[]{new StructPollfd()});
        } catch (ErrnoException e) {
            threw = e.errno == OsConstants.ECONNRESET;
        }
        check(threw, "expected ECONNRESET to propagate from run()");
        check(BluetoothGatt.last != null && BluetoothGatt.last.closeCalls == 1,
                "expected gatt.close() on ECONNRESET");

        // Verify send() still calls stop() on non-EINTR write failure.
        SystemClock.nowMs = 1000;
        BluetoothLink.shutdownCalls = 0;
        final BluetoothGattClient client2 = new BluetoothGattClient(
                new FileDescriptor(), Collections.singletonList(new ParcelUuid(SERVICE)));
        Os.handler = new Os.Handler() {
            @Override public int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
                if (timeoutMs == 0) return 0;
                prepareReady(client2);
                return 0;
            }
            @Override public int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                return 0;
            }
            @Override public int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
                throw new ErrnoException("write", OsConstants.ECONNRESET);
            }
        };
        final int[] loop = {0};
        final Os.Handler inner = Os.handler;
        Os.handler = new Os.Handler() {
            @Override public int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
                if (timeoutMs > 0 && loop[0]++ > 0) SystemClock.nowMs = 20_000;
                return inner.poll(fds, timeoutMs);
            }
            @Override public int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException {
                return inner.read(fd, buf, off, len);
            }
            @Override public int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, java.io.InterruptedIOException {
                return inner.write(fd, buf, off, len);
            }
        };
        client2.run(new Context(), new BluetoothDevice(), new StructPollfd[]{new StructPollfd()});
        check(BluetoothLink.shutdownCalls == 1, "expected stop()/shutdown on write ECONNRESET, got " + BluetoothLink.shutdownCalls);
    }

    public static void main(String[] args) throws Exception {
        testInitialPollRetriesEintr();
        testLoopPollAndReadAndWriteRetryEintr();
        testNonEintrReadAndWriteStillStop();
        System.out.println("BluetoothGattClientTest: ok");
    }
}
"""


class BluetoothGattClientTest(unittest.TestCase):
    def test_eintr_retry_and_deadline(self) -> None:
        javac = shutil.which("javac")
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("javac/java unavailable")
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sources = []
            for fqn, body in STUBS.items():
                pkg, name = fqn.rsplit(".", 1)
                p = root / pkg.replace(".", "/") / f"{name}.java"
                p.parent.mkdir(parents=True, exist_ok=True)
                kind = "final class" if pkg == "dev.idroid.panel" else "public class"
                ext = " extends Exception" if name == "ErrnoException" else ""
                p.write_text(f"package {pkg};\n{kind} {name}{ext} {{\n{body}\n}}\n", encoding="utf-8")
                sources.append(str(p))
            test_file = root / "dev/idroid/panel/BluetoothGattClientTest.java"
            test_file.parent.mkdir(parents=True, exist_ok=True)
            test_file.write_text(TEST_SRC, encoding="utf-8")
            sources.append(str(test_file))
            sources.append(str(PANEL / "BluetoothAttributes.java"))
            sources.append(str(PANEL / "BluetoothGattClient.java"))
            out = root / "out"
            out.mkdir()
            comp = subprocess.run(
                [javac, "--release", "8", "-d", str(out), *sources],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                [java, "-cp", str(out), "dev.idroid.panel.BluetoothGattClientTest"],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
