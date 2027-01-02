# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
ORIENT = ROOT / "app/src/dev/idroid/panel/OrientationLockSync.java"
ORIENT_STATE = ROOT / "app/src/dev/idroid/panel/OrientationLockSyncState.java"

STUBS = {
    "android/content/ContentResolver.java": """
package android.content;
import android.database.ContentObserver;
import android.net.Uri;
public class ContentResolver {
    public boolean throwOnRegister;
    public Runnable onRegisterHook;
    public int registerCalls;
    public int unregisterCalls;
    public void registerContentObserver(Uri uri, boolean notify, ContentObserver observer) {
        registerCalls++;
        if (throwOnRegister) throw new SecurityException("denied");
        if (onRegisterHook != null) onRegisterHook.run();
    }
    public void unregisterContentObserver(ContentObserver observer) {
        unregisterCalls++;
    }
}
""",
    "android/content/Context.java": """
package android.content;
import java.io.File;
public class Context {
    public final ContentResolver resolver = new ContentResolver();
    public File filesDir;
    public Context getApplicationContext() { return this; }
    public ContentResolver getContentResolver() { return resolver; }
    public File getFilesDir() { return filesDir; }
}
""",
    "android/content/pm/ActivityInfo.java": """
package android.content.pm;
public class ActivityInfo {
    public static final int SCREEN_ORIENTATION_UNSPECIFIED = -1;
    public static final int SCREEN_ORIENTATION_PORTRAIT = 1;
    public static final int SCREEN_ORIENTATION_LOCKED = 14;
    public static final int SCREEN_ORIENTATION_FULL_SENSOR = 10;
    public static final int SCREEN_ORIENTATION_FULL_USER = 13;
}
""",
    "android/database/ContentObserver.java": """
package android.database;
import android.os.Handler;
public abstract class ContentObserver {
    public ContentObserver(Handler h) {}
    public void onChange(boolean selfChange) {}
}
""",
    "android/net/Uri.java": """
package android.net;
public class Uri {}
""",
    "android/os/FileObserver.java": """
package android.os;
public abstract class FileObserver {
    public static final int CLOSE_WRITE = 8;
    public static final int MOVED_TO = 128;
    public static int startCalls;
    public static int stopCalls;
    public FileObserver(String path, int mask) {}
    public void startWatching() { startCalls++; }
    public void stopWatching() { stopCalls++; }
    public abstract void onEvent(int event, String path);
}
""",
    "android/os/Handler.java": """
package android.os;
public class Handler {
    public Handler(Looper l) {}
    public boolean postDelayed(Runnable r, long ms) { return true; }
    public boolean postAtTime(Runnable r, long uptimeMs) { return true; }
    public void removeCallbacks(Runnable r) {}
}
""",
    "android/os/Looper.java": """
package android.os;
public class Looper {
    public static Looper getMainLooper() { return new Looper(); }
}
""",
    "android/os/SystemClock.java": """
package android.os;
public class SystemClock {
    public static long uptimeMillis() { return 1000L; }
}
""",
    "android/provider/Settings.java": """
package android.provider;
import android.content.ContentResolver;
import android.net.Uri;
public class Settings {
    public static final class System {
        public static final String ACCELEROMETER_ROTATION = "accelerometer_rotation";
        public static Uri getUriFor(String name) { return new Uri(); }
        public static int getInt(ContentResolver cr, String name, int def) { return def; }
    }
}
""",
    "android/util/Log.java": """
package android.util;
public class Log {
    public static int w(String tag, String msg) { return 0; }
    public static int w(String tag, String msg, Throwable t) { return 0; }
    public static int i(String tag, String msg) { return 0; }
}
""",
    "dev/idroid/panel/BootStats.java": """
package dev.idroid.panel;
final class BootStats {}
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
enum Device {
    PHONE, PAD;
    File home(Context c) { return c.getFilesDir(); }
}
""",
    "dev/idroid/panel/Installer.java": """
package dev.idroid.panel;
import android.content.Context;
final class Installer {
    static boolean quickAction(Context c, byte action) { return true; }
    static boolean setOrientationLocked(Context c, Device d, boolean locked) { return true; }
}
""",
    "dev/idroid/panel/Kernel.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
final class Kernel {
    static File home(Context c) { return c.getFilesDir(); }
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.content.Context;
import android.os.FileObserver;
import java.io.File;

public class OrientationLockSyncLifecycleHarness {
    public static void main(String[] args) {
        Context ctx = new Context();
        ctx.filesDir = new File(args[0]);
        OrientationLockSync sync = new OrientationLockSync(ctx, Device.PHONE, () -> {}, () -> true, () -> {});

        // 1. If registerContentObserver throws, state rolls back so stop() doesn't unregister and start() can retry.
        ctx.resolver.throwOnRegister = true;
        boolean threw = false;
        try {
            sync.start();
        } catch (SecurityException expected) {
            threw = true;
        }
        if (!threw) throw new AssertionError("expected SecurityException");
        sync.stop();
        if (ctx.resolver.unregisterCalls != 0) {
            throw new AssertionError("must not unregister failed observer");
        }

        // 2. After rollback, a subsequent start() succeeds cleanly.
        ctx.resolver.throwOnRegister = false;
        int startsBefore = FileObserver.startCalls;
        sync.start();
        if (FileObserver.startCalls != startsBefore + 1) {
            throw new AssertionError("expected start() to succeed after rollback");
        }
        sync.stop();
        if (ctx.resolver.unregisterCalls != 1) {
            throw new AssertionError("expected 1 unregister after stop()");
        }

        // 3. If stop() races during start() right after registerContentObserver(), observers are cleaned up.
        ctx.resolver.unregisterCalls = 0;
        FileObserver.startCalls = 0;
        FileObserver.stopCalls = 0;
        ctx.resolver.onRegisterHook = sync::stop;
        sync.start();
        ctx.resolver.onRegisterHook = null;
        if (ctx.resolver.unregisterCalls < 1 || FileObserver.stopCalls < 1) {
            throw new AssertionError("concurrent stop() leaked observers: unreg="
                    + ctx.resolver.unregisterCalls + " foStop=" + FileObserver.stopCalls);
        }
    }
}
"""


class OrientationLockSyncLifecycleTest(unittest.TestCase):
    def test_start_rollback_and_concurrent_stop(self):
        javac = shutil.which("javac")
        java = shutil.which("java")
        self.assertIsNotNone(javac, "javac not found")
        self.assertIsNotNone(java, "java not found")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            classes = Path(tmp) / "classes"
            files_dir = Path(tmp) / "files"
            classes.mkdir()
            files_dir.mkdir()
            for rel, content in STUBS.items():
                path = src / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content, encoding="utf-8")
            harness = src / "dev/idroid/panel/OrientationLockSyncLifecycleHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(ORIENT_STATE), str(ORIENT)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.OrientationLockSyncLifecycleHarness", str(files_dir)],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
