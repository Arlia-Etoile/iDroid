# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BT_INQUIRY = ROOT / "app/src/dev/idroid/panel/BluetoothInquiry.java"
BT_PAIRING = ROOT / "app/src/dev/idroid/panel/BluetoothPairing.java"

STUBS = {
    "android/Manifest.java": """
package android;
public final class Manifest {
    public static final class permission {
        public static final String BLUETOOTH_PRIVILEGED = "android.permission.BLUETOOTH_PRIVILEGED";
        public static final String BLUETOOTH_ADVERTISE = "android.permission.BLUETOOTH_ADVERTISE";
    }
}
""",
    "android/app/Activity.java": """
package android.app;
import android.content.Context;
import android.content.Intent;
public class Activity extends Context {
    public boolean hasWindowFocus() { return true; }
    public boolean isFinishing() { return false; }
    public boolean isDestroyed() { return false; }
    public boolean isInPictureInPictureMode() { return false; }
    public void requestPermissions(String[] perms, int code) {}
    public void startActivityForResult(Intent i, int code) {}
}
""",
    "android/bluetooth/BluetoothAdapter.java": """
package android.bluetooth;
import java.util.Collections;
import java.util.Set;
public class BluetoothAdapter {
    public static final String ACTION_CONNECTION_STATE_CHANGED = "android.bluetooth.adapter.action.CONNECTION_STATE_CHANGED";
    public static final String ACTION_DISCOVERY_FINISHED = "android.bluetooth.adapter.action.DISCOVERY_FINISHED";
    public static final String ACTION_STATE_CHANGED = "android.bluetooth.adapter.action.STATE_CHANGED";
    public static final String ACTION_REQUEST_DISCOVERABLE = "android.bluetooth.adapter.action.REQUEST_DISCOVERABLE";
    public static final String EXTRA_DISCOVERABLE_DURATION = "android.bluetooth.adapter.extra.DISCOVERABLE_DURATION";
    public static final String EXTRA_CONNECTION_STATE = "android.bluetooth.adapter.extra.CONNECTION_STATE";
    public static final int STATE_DISCONNECTED = 0;
    public static final int STATE_DISCONNECTING = 3;
    public static final int SCAN_MODE_CONNECTABLE = 21;
    public static final int SCAN_MODE_CONNECTABLE_DISCOVERABLE = 23;
    public int cancelDiscoveryCalls;
    public boolean startDiscovery() { return true; }
    public boolean cancelDiscovery() { cancelDiscoveryCalls++; return true; }
    public boolean isEnabled() { return true; }
    public boolean isDiscovering() { return false; }
    public int getScanMode() { return SCAN_MODE_CONNECTABLE; }
    public int getProfileConnectionState(int profile) { return BluetoothProfile.STATE_DISCONNECTED; }
    public Set<BluetoothDevice> getBondedDevices() { return Collections.emptySet(); }
    public BluetoothDevice getRemoteDevice(byte[] address) { return null; }
}
""",
    "android/bluetooth/BluetoothClass.java": """
package android.bluetooth;
public class BluetoothClass {
    public static class Device {
        public static class Major {
            public static final int AUDIO_VIDEO = 0x0400;
        }
    }
    public int getDeviceClass() { return 0x0404; }
    public int getMajorDeviceClass() { return Device.Major.AUDIO_VIDEO; }
    public boolean hasService(int service) { return false; }
}
""",
    "android/bluetooth/BluetoothDevice.java": """
package android.bluetooth;
public class BluetoothDevice {
    public static final String ACTION_FOUND = "android.bluetooth.device.action.FOUND";
    public static final String ACTION_NAME_CHANGED = "android.bluetooth.device.action.NAME_CHANGED";
    public static final String ACTION_CLASS_CHANGED = "android.bluetooth.device.action.CLASS_CHANGED";
    public static final String ACTION_ACL_CONNECTED = "android.bluetooth.device.action.ACL_CONNECTED";
    public static final String ACTION_BOND_STATE_CHANGED = "android.bluetooth.device.action.BOND_STATE_CHANGED";
    public static final String EXTRA_DEVICE = "android.bluetooth.device.extra.DEVICE";
    public static final String EXTRA_DISCOVERY_RESULT_TYPE = "android.bluetooth.device.extra.DISCOVERY_RESULT_TYPE";
    public static final String EXTRA_RSSI = "android.bluetooth.device.extra.RSSI";
    public static final String EXTRA_CLASS = "android.bluetooth.device.extra.CLASS";
    public static final String EXTRA_NAME = "android.bluetooth.device.extra.NAME";
    public static final String EXTRA_TRANSPORT = "android.bluetooth.device.extra.TRANSPORT";
    public static final String EXTRA_PREVIOUS_BOND_STATE = "android.bluetooth.device.extra.PREVIOUS_BOND_STATE";
    public static final String EXTRA_BOND_STATE = "android.bluetooth.device.extra.BOND_STATE";
    public static final int DEVICE_TYPE_UNKNOWN = 0;
    public static final int DEVICE_TYPE_CLASSIC = 1;
    public static final int DEVICE_TYPE_LE = 2;
    public static final int DEVICE_TYPE_DUAL = 3;
    public static final int TRANSPORT_AUTO = 0;
    public static final int TRANSPORT_BREDR = 1;
    public static final int TRANSPORT_LE = 2;
    public static final int BOND_NONE = 10;
    public static final int BOND_BONDING = 11;
    public static final int BOND_BONDED = 12;
    public boolean isConnected(int transport) { return false; }
    public int getType() { return DEVICE_TYPE_CLASSIC; }
    public int getBondState() { return BOND_NONE; }
    public Object getBondStatus(int transport) { return null; }
    public boolean createBond(int transport) { return false; }
    public BluetoothClass getBluetoothClass() { return new BluetoothClass(); }
    public String getAddress() { return "00:11:22:33:44:55"; }
    public String getName() { return "Test"; }
}
""",
    "android/bluetooth/BluetoothManager.java": """
package android.bluetooth;
import java.util.Collections;
import java.util.List;
public class BluetoothManager {
    public List<BluetoothDevice> getConnectedDevices(int profile) { return Collections.emptyList(); }
}
""",
    "android/bluetooth/BluetoothProfile.java": """
package android.bluetooth;
public interface BluetoothProfile {
    int A2DP = 2;
    int HEADSET = 1;
    int GATT = 7;
    int GATT_SERVER = 8;
    int STATE_DISCONNECTED = 0;
    int STATE_CONNECTING = 1;
    int STATE_DISCONNECTING = 3;
    int STATE_CONNECTED = 2;
}
""",
    "android/content/BroadcastReceiver.java": """
package android.content;
public abstract class BroadcastReceiver {
    public abstract void onReceive(Context context, Intent intent);
}
""",
    "android/content/IntentFilter.java": """
package android.content;
public class IntentFilter {
    public IntentFilter(String action) {}
    public void addAction(String action) {}
}
""",
    "android/content/Intent.java": """
package android.content;
public class Intent {
    public Intent(String action) {}
    public String getAction() { return null; }
    public Intent putExtra(String k, int v) { return this; }
    public <T> T getParcelableExtra(String name) { return null; }
    public int getIntExtra(String name, int def) { return def; }
    public boolean hasExtra(String name) { return false; }
    public short getShortExtra(String name, short def) { return def; }
    public String getStringExtra(String name) { return null; }
}
""",
    "android/content/Context.java": """
package android.content;
import android.bluetooth.BluetoothManager;
import android.content.pm.PackageManager;
public class Context {
    public static final int RECEIVER_EXPORTED = 2;
    public int unregisterCalls;
    public boolean throwOnUnregister;
    public Intent registerReceiver(BroadcastReceiver r, IntentFilter f, String perm, Object h, int flags) {
        return null;
    }
    public void unregisterReceiver(BroadcastReceiver r) {
        unregisterCalls++;
        if (throwOnUnregister) throw new IllegalArgumentException("Receiver not registered");
    }
    @SuppressWarnings("unchecked")
    public int checkSelfPermission(String permission) { return PackageManager.PERMISSION_GRANTED; }
    public <T> T getSystemService(Class<T> cls) {
        if (cls == BluetoothManager.class) return (T) new BluetoothManager();
        if (cls == android.media.AudioManager.class) return (T) new android.media.AudioManager();
        return null;
    }
}
""",
    "android/content/pm/PackageManager.java": """
package android.content.pm;
public class PackageManager {
    public static final int PERMISSION_GRANTED = 0;
}
""",
    "android/media/AudioDeviceInfo.java": """
package android.media;
public class AudioDeviceInfo {
    public static final int TYPE_BLE_HEADSET = 26;
    public static final int TYPE_BLE_SPEAKER = 27;
    public static final int TYPE_HEARING_AID = 23;
    public int getType() { return 0; }
}
""",
    "android/media/AudioManager.java": """
package android.media;
public class AudioManager {
    public static final int MODE_NORMAL = 0;
    public static final int GET_DEVICES_OUTPUTS = 2;
    public int getMode() { return MODE_NORMAL; }
    public boolean isMusicActive() { return false; }
    public AudioDeviceInfo[] getDevices(int flags) { return new AudioDeviceInfo[0]; }
}
""",
    "android/net/LocalSocket.java": """
package android.net;
import java.io.FileDescriptor;
import java.io.IOException;
public class LocalSocket {
    public final FileDescriptor fd = new FileDescriptor();
    public int closeCalls;
    public FileDescriptor getFileDescriptor() { return fd; }
    public void close() throws IOException { closeCalls++; }
}
""",
    "android/net/MacAddress.java": """
package android.net;
public class MacAddress {
    public static MacAddress fromString(String s) { return new MacAddress(); }
    public byte[] toByteArray() { return new byte[6]; }
}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static class VERSION { public static int SDK_INT = 35; }
}
""",
    "android/os/Handler.java": """
package android.os;
public class Handler {
    public Handler(Looper looper) {}
    public void removeCallbacks(Runnable r) {}
    public boolean postDelayed(Runnable r, long delay) { return true; }
}
""",
    "android/os/Looper.java": """
package android.os;
public class Looper {
    private static final Looper MAIN = new Looper();
    private final MessageQueue queue = new MessageQueue();
    public static Looper getMainLooper() { return MAIN; }
    public MessageQueue getQueue() { return queue; }
}
""",
    "android/os/MessageQueue.java": """
package android.os;
import java.io.FileDescriptor;
public class MessageQueue {
    public interface OnFileDescriptorEventListener {
        int EVENT_INPUT = 1;
        int onFileDescriptorEvents(FileDescriptor fd, int events);
    }
    public int addCalls;
    public int removeCalls;
    public void addOnFileDescriptorEventListener(FileDescriptor fd, int events, OnFileDescriptorEventListener l) {
        addCalls++;
    }
    public void removeOnFileDescriptorEventListener(FileDescriptor fd) {
        removeCalls++;
    }
}
""",
    "android/os/SystemClock.java": """
package android.os;
public class SystemClock {
    public static long elapsedRealtime() { return 1000L; }
}
""",
    "android/system/ErrnoException.java": """
package android.system;
public class ErrnoException extends Exception {}
""",
    "android/system/OsConstants.java": """
package android.system;
public class OsConstants {
    public static final int POLLIN = 1;
    public static final int SHUT_RDWR = 2;
}
""",
    "android/system/StructPollfd.java": """
package android.system;
import java.io.FileDescriptor;
public class StructPollfd {
    public FileDescriptor fd;
    public short events;
    public short revents;
}
""",
    "android/system/Os.java": """
package android.system;
import java.io.FileDescriptor;
import java.io.IOException;
public class Os {
    public static int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException { return 0; }
    public static int write(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, IOException { return len; }
    public static int read(FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException, IOException { return 0; }
    public static void shutdown(FileDescriptor fd, int how) throws ErrnoException {}
}
""",
    "android/util/Log.java": """
package android.util;
public final class Log {
    public static int i(String tag, String msg) { return 0; }
}
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
enum Device {
    PHONE;
    static Device current(Context c) { return PHONE; }
    boolean iphone() { return this == PHONE; }
}
""",
    "dev/idroid/panel/Kernel.java": """
package dev.idroid.panel;
final class Kernel {
    static int generation() { return 1; }
    static boolean carPlayBluetooth() { return false; }
}
""",
    "dev/idroid/panel/BluetoothLink.java": """
package dev.idroid.panel;
import android.bluetooth.BluetoothAdapter;
import android.content.Context;
final class BluetoothLink {
    static BluetoothAdapter adapter;
    static BluetoothAdapter adapter(Context c) { return adapter; }
    static boolean permitted(Context c) { return true; }
}
""",
    "dev/idroid/panel/BluetoothCarPlay.java": """
package dev.idroid.panel;
import android.app.Activity;
import android.bluetooth.BluetoothDevice;
import android.net.LocalSocket;
final class BluetoothCarPlay {
    static class Candidate {
        byte[] record;
        void reported() {}
    }
    static class Session {
        BluetoothDevice peer;
        int keySize() { return 16; }
        void close() {}
    }
    interface Gate { boolean allow(); }
    BluetoothCarPlay(Activity a, LocalSocket s, Gate g) {}
    void listen() {}
    void close() {}
    boolean waitingForSelection() { return false; }
    Session take(BluetoothDiscovery.AudioPeers<BluetoothDevice> audio, byte[] req, long at) { return null; }
    Candidate candidate() { return null; }
}
""",
    "dev/idroid/panel/BluetoothOutput.java": """
package dev.idroid.panel;
import android.app.Activity;
import android.bluetooth.BluetoothDevice;
import android.content.Context;
import android.net.LocalSocket;
final class BluetoothOutput implements Runnable {
    BluetoothOutput(Activity a, BluetoothDevice d, LocalSocket s, BluetoothCarPlay.Session c) {}
    static BluetoothDevice active(Context c, android.bluetooth.BluetoothAdapter a) { return null; }
    static int keySize(Context c, BluetoothDevice d) { return 16; }
    boolean focus(boolean foreground) { return false; }
    void stop() {}
    @Override public void run() {}
}
""",
    "dev/idroid/panel/BluetoothDiscovery.java": """
package dev.idroid.panel;
import java.util.function.BooleanSupplier;
final class BluetoothDiscovery {
    static final int SCAN_MS = 100;
    static class AudioPeers<T> {
        boolean recent(byte[] req, long at) { return false; }
        boolean routed(byte[] req, long at) { return false; }
        void route(byte[] rec, long at) {}
        void report(byte[] rec, T dev, long at) {}
        T take(byte[] req, long at) { return null; }
        void clear() {}
        void input(long at) {}
    }
    static class BondWindow<T> {
        static final int VISIBLE_SECONDS = 60;
        BondWindow(int seconds, long now) {}
        long remaining(long now) { return 1000L; }
        boolean start(T d, boolean v, long now) { return true; }
        boolean matches(T d) { return true; }
        long waitForRoute(long now) { return now + 1000L; }
        void waitForGuest(long now) {}
        void observeClassicLink(T d) {}
        boolean sawClassicLink(T d) { return false; }
    }
    boolean tryStart(long now, BooleanSupplier start) { return start.getAsBoolean(); }
    String startFailure(long now, BooleanSupplier start) { return start.getAsBoolean() ? null : "startDiscovery"; }
    static int accessoryWait(long req, long now) { return 0; }
    static byte[] accessory(byte[] mac, int cod, int rssi, String name) { return new byte[1]; }
    static byte[] bond(byte[] mac, int cod, String name) { return new byte[1]; }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.app.Activity;
import android.bluetooth.BluetoothAdapter;
import android.net.LocalSocket;
import android.os.Looper;
import android.os.MessageQueue;
import android.system.StructPollfd;
import java.io.FileDescriptor;

public class BluetoothReceiverTeardownHarness {
    public static void main(String[] args) throws Exception {
        // 1. BluetoothInquiry.scan must still call cancelDiscovery() when unregisterReceiver throws.
        BluetoothAdapter adapter = new BluetoothAdapter();
        BluetoothLink.adapter = adapter;
        Activity ctx = new Activity();
        ctx.throwOnUnregister = true;
        BluetoothPairing pairing = new BluetoothPairing(ctx);
        StructPollfd pfd = new StructPollfd();
        pfd.fd = new FileDescriptor();
        BluetoothInquiry.scan(ctx, new StructPollfd[]{pfd}, new BluetoothDiscovery(), pairing, 1000L);
        if (ctx.unregisterCalls != 1 || adapter.cancelDiscoveryCalls != 1) {
            throw new AssertionError("inquiry teardown failed: unreg=" + ctx.unregisterCalls
                    + " cancel=" + adapter.cancelDiscoveryCalls);
        }

        // 2. Normal BluetoothInquiry.scan unregisters once and cancels discovery once.
        ctx.throwOnUnregister = false;
        BluetoothInquiry.scan(ctx, new StructPollfd[]{pfd}, new BluetoothDiscovery(), pairing, 1000L);
        if (ctx.unregisterCalls != 2 || adapter.cancelDiscoveryCalls != 2) {
            throw new AssertionError("normal inquiry teardown failed: unreg=" + ctx.unregisterCalls
                    + " cancel=" + adapter.cancelDiscoveryCalls);
        }

        // 3. BluetoothPairing.stop must remove fd listener, clear state, and close peer socket
        // even when unregisterReceiver throws IllegalArgumentException.
        ctx.throwOnUnregister = true;
        LocalSocket sock = new LocalSocket();
        MessageQueue queue = Looper.getMainLooper().getQueue();
        int removeBefore = queue.removeCalls;
        pairing.focus(true);
        pairing.request(sock);
        pairing.result(60);
        int unregBefore = ctx.unregisterCalls;
        pairing.stop();
        if (ctx.unregisterCalls != unregBefore + 1) {
            throw new AssertionError("expected unregisterReceiver call on pairing stop");
        }
        if (queue.removeCalls != removeBefore + 1) {
            throw new AssertionError("fd listener leaked when unregisterReceiver threw");
        }
        if (sock.closeCalls != 1) {
            throw new AssertionError("peer socket leaked when unregisterReceiver threw: " + sock.closeCalls);
        }
        // Calling stop() again is a clean no-op once state is cleared.
        pairing.stop();
        if (sock.closeCalls != 1 || queue.removeCalls != removeBefore + 1) {
            throw new AssertionError("unexpected second teardown");
        }
        System.out.println("bluetooth_receiver_teardown: ok");
    }
}
"""


class BluetoothReceiverTeardownTest(unittest.TestCase):
    def test_unregister_failure_completes_teardown(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac not found")
        self.assertIsNotNone(java, "java not found")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            classes = Path(tmp) / "classes"
            classes.mkdir()
            for rel, content in STUBS.items():
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            harness = src / "dev/idroid/panel/BluetoothReceiverTeardownHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(BT_INQUIRY), str(BT_PAIRING)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.BluetoothReceiverTeardownHarness"],
                capture_output=True, text=True, timeout=15,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)
            self.assertIn("bluetooth_receiver_teardown: ok", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
