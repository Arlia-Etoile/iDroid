# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
BATTERY_LINK = ROOT / "app/src/dev/idroid/panel/BatteryLink.java"

STUBS = {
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
}
""",
    "android/content/Intent.java": """
package android.content;
import java.util.HashMap;
import java.util.Map;
public class Intent {
    public static final String ACTION_BATTERY_CHANGED = "android.intent.action.BATTERY_CHANGED";
    private final Map<String, Object> extras = new HashMap<>();
    public Intent putInt(String k, int v) { extras.put(k, v); return this; }
    public Intent putBoolean(String k, boolean v) { extras.put(k, v); return this; }
    public int getIntExtra(String name, int def) {
        Object v = extras.get(name);
        return v instanceof Integer ? (Integer) v : def;
    }
    public boolean getBooleanExtra(String name, boolean def) {
        Object v = extras.get(name);
        return v instanceof Boolean ? (Boolean) v : def;
    }
}
""",
    "android/content/Context.java": """
package android.content;
import android.os.BatteryManager;
import java.io.File;
public class Context {
    public static final int RECEIVER_NOT_EXPORTED = 4;
    public int registerCalls;
    public int stickyCalls;
    public int unregisterCalls;
    public boolean throwOnRegister;
    public boolean throwOnSticky;
    public Intent stickyIntent;
    public BroadcastReceiver lastReceiver;
    public BatteryManager batteryManager;
    public File filesDir;
    public Context getApplicationContext() { return this; }
    public File getFilesDir() { return filesDir; }
    public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter, int flags) {
        return registerReceiver(receiver, filter);
    }
    public Intent registerReceiver(BroadcastReceiver receiver, IntentFilter filter) {
        if (receiver == null) {
            stickyCalls++;
            if (throwOnSticky) throw new RuntimeException("sticky read failed");
            return stickyIntent;
        }
        registerCalls++;
        if (throwOnRegister) throw new SecurityException("register failed");
        lastReceiver = receiver;
        return null;
    }
    public void unregisterReceiver(BroadcastReceiver receiver) {
        unregisterCalls++;
        if (receiver == lastReceiver) lastReceiver = null;
    }
    @SuppressWarnings("unchecked")
    public <T> T getSystemService(Class<T> serviceClass) {
        if (serviceClass == BatteryManager.class) return (T) batteryManager;
        return null;
    }
}
""",
    "android/os/BatteryManager.java": """
package android.os;
public class BatteryManager {
    public static final String EXTRA_LEVEL = "level";
    public static final String EXTRA_SCALE = "scale";
    public static final String EXTRA_STATUS = "status";
    public static final String EXTRA_PLUGGED = "plugged";
    public static final String EXTRA_PRESENT = "present";
    public static final String EXTRA_TEMPERATURE = "temperature";
    public static final String EXTRA_VOLTAGE = "voltage";
    public static final String EXTRA_CYCLE_COUNT = "cycle_count";
    public static final int BATTERY_STATUS_UNKNOWN = 1;
    public static final int BATTERY_STATUS_CHARGING = 2;
    public static final int BATTERY_STATUS_DISCHARGING = 3;
    public static final int BATTERY_PROPERTY_CURRENT_NOW = 2;
    public static final int BATTERY_PROPERTY_CHARGE_COUNTER = 1;
    public int currentNow;
    public int chargeCounter;
    public int getIntProperty(int id) {
        if (id == BATTERY_PROPERTY_CURRENT_NOW) return currentNow;
        if (id == BATTERY_PROPERTY_CHARGE_COUNTER) return chargeCounter;
        return Integer.MIN_VALUE;
    }
}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static class VERSION {
        public static int SDK_INT = 35;
    }
}
""",
    "android/os/Process.java": """
package android.os;
public class Process {
    public static int myUid() { return 1000; }
}
""",
    "android/net/Credentials.java": """
package android.net;
public class Credentials {
    public int getUid() { return 1000; }
}
""",
    "android/net/LocalSocketAddress.java": """
package android.net;
public class LocalSocketAddress {
    public enum Namespace { FILESYSTEM }
    public LocalSocketAddress(String name, Namespace ns) {}
}
""",
    "android/net/LocalSocket.java": """
package android.net;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.concurrent.BlockingQueue;
import java.util.concurrent.LinkedBlockingQueue;
public class LocalSocket {
    public static final BlockingQueue<byte[]> sent = new LinkedBlockingQueue<>();
    private final Object readLock = new Object();
    private boolean closed;
    public void connect(LocalSocketAddress address) throws IOException {}
    public Credentials getPeerCredentials() { return new Credentials(); }
    public InputStream getInputStream() {
        return new InputStream() {
            @Override public int read() throws IOException {
                synchronized (readLock) {
                    while (!closed) {
                        try { readLock.wait(); } catch (InterruptedException e) { return -1; }
                    }
                    return -1;
                }
            }
        };
    }
    public OutputStream getOutputStream() {
        return new ByteArrayOutputStream() {
            @Override public void flush() throws IOException {
                if (size() > 0) {
                    sent.add(toByteArray());
                    reset();
                }
            }
        };
    }
    public void shutdownInput() throws IOException { close(); }
    public void shutdownOutput() throws IOException {}
    public void close() throws IOException {
        synchronized (readLock) {
            closed = true;
            readLock.notifyAll();
        }
    }
}
""",
    "android/util/Log.java": """
package android.util;
public final class Log {
    public static int w(String tag, String msg, Throwable tr) { return 0; }
}
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
enum Device {
    PHONE, WATCH, MAC;
    static Device current(Context c) { return PHONE; }
    File home(Context c) { return c.getFilesDir(); }
    boolean ios() { return this == PHONE; }
}
""",
    "dev/idroid/panel/BootWait.java": """
package dev.idroid.panel;
final class BootWait {
    static long retryDelayMs(int attempt, long baseMs) { return 1000L; }
}
""",
    "dev/idroid/panel/LocationLink.java": """
package dev.idroid.panel;
final class LocationLink {
    static final int MAGIC = 0x434C4449;
}
""",
    "dev/idroid/panel/LocalSocketInput.java": """
package dev.idroid.panel;
import java.io.FilterInputStream;
import java.io.InputStream;
final class LocalSocketInput extends FilterInputStream {
    LocalSocketInput(InputStream in) { super(in); }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.content.Context;
import android.content.Intent;
import android.net.LocalSocket;
import android.os.BatteryManager;
import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.TimeUnit;

public class BatteryLinkStartupHarness {
    private static Intent batteryIntent(int level, int status, int plugged) {
        return new Intent()
                .putInt(BatteryManager.EXTRA_LEVEL, level)
                .putInt(BatteryManager.EXTRA_SCALE, 100)
                .putInt(BatteryManager.EXTRA_STATUS, status)
                .putInt(BatteryManager.EXTRA_PLUGGED, plugged)
                .putBoolean(BatteryManager.EXTRA_PRESENT, true)
                .putInt(BatteryManager.EXTRA_TEMPERATURE, 315)
                .putInt(BatteryManager.EXTRA_VOLTAGE, 4120)
                .putInt(BatteryManager.EXTRA_CYCLE_COUNT, 12);
    }

    public static void main(String[] args) throws Exception {
        try {
            run();
            System.out.println("battery_link_startup: ok");
            System.exit(0);
        } catch (Throwable t) {
            t.printStackTrace(System.err);
            System.exit(1);
        }
    }

    private static void run() throws Exception {
        Context ctx = new Context();
        ctx.filesDir = new File(System.getProperty("java.io.tmpdir"));
        ctx.stickyIntent = batteryIntent(77, BatteryManager.BATTERY_STATUS_CHARGING, 2);
        ctx.batteryManager = null;

        // 1. Register failure must not latch started=true.
        ctx.throwOnRegister = true;
        try {
            BatteryLink.start(ctx);
            throw new AssertionError("expected SecurityException");
        } catch (SecurityException expected) {}
        if (ctx.unregisterCalls != 0) throw new AssertionError("unexpected unregister");

        // 2. Sticky broadcast failure must unregister the receiver and allow retry.
        ctx.throwOnRegister = false;
        ctx.throwOnSticky = true;
        try {
            BatteryLink.start(ctx);
            throw new AssertionError("expected RuntimeException");
        } catch (RuntimeException expected) {}
        if (ctx.unregisterCalls != 1 || ctx.lastReceiver != null) {
            throw new AssertionError("receiver leaked after sticky failure: unreg=" + ctx.unregisterCalls);
        }

        // 3. Retry with null BatteryManager succeeds and publishes Intent fields with fallback sentinels.
        ctx.throwOnSticky = false;
        BatteryLink.start(ctx);
        byte[] pkt = LocalSocket.sent.poll(5, TimeUnit.SECONDS);
        if (pkt == null || pkt.length != 40) throw new AssertionError("missing 40-byte battery packet");
        ByteBuffer b = ByteBuffer.wrap(pkt).order(ByteOrder.LITTLE_ENDIAN);
        if (b.getInt(0) != 0x54424449 || b.getInt(4) != 77 || b.getInt(8) != 2
                || b.getInt(12) != 2 || b.getInt(20) != 315 || b.getInt(24) != 4120
                || b.getInt(28) != 0 || b.getInt(32) != -1 || b.getInt(36) != 12) {
            throw new AssertionError("unexpected null-BatteryManager packet");
        }

        // 4. Subsequent start() is a no-op once startup succeeded (calls 1..3 were fail, fail, success).
        BatteryLink.start(ctx);
        if (ctx.registerCalls != 3) throw new AssertionError("started flag did not latch after success: " + ctx.registerCalls);

        // 5. Normal BatteryManager reading updates current and charge accurately.
        BatteryManager bm = new BatteryManager();
        bm.currentNow = -250_000;
        bm.chargeCounter = 3_456_000;
        ctx.batteryManager = bm;
        ctx.lastReceiver.onReceive(ctx, batteryIntent(65, BatteryManager.BATTERY_STATUS_DISCHARGING, 0));
        byte[] pkt2 = LocalSocket.sent.poll(5, TimeUnit.SECONDS);
        if (pkt2 == null || pkt2.length != 40) throw new AssertionError("missing second battery packet");
        ByteBuffer b2 = ByteBuffer.wrap(pkt2).order(ByteOrder.LITTLE_ENDIAN);
        if (b2.getInt(4) != 65 || b2.getInt(28) != -250 || b2.getInt(32) != 3456) {
            throw new AssertionError("unexpected normal packet: pct=" + b2.getInt(4)
                    + " cur=" + b2.getInt(28) + " chg=" + b2.getInt(32));
        }
    }
}
"""


class BatteryLinkStartupTest(unittest.TestCase):
    def test_startup_rollback_and_null_battery_manager(self):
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
            harness = src / "dev/idroid/panel/BatteryLinkStartupHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(BATTERY_LINK)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.BatteryLinkStartupHarness"],
                capture_output=True, text=True, timeout=15,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)
            self.assertIn("battery_link_startup: ok", run_res.stdout)


if __name__ == "__main__":
    unittest.main()
