# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
DL_SERVICE = ROOT / "app/src/dev/idroid/panel/DownloadService.java"

STUBS = {
    "android/app/Notification.java": """
package android.app;
import android.content.Context;
import android.graphics.drawable.Icon;
public class Notification {
    public static class Builder {
        public Builder(Context c, String ch) {}
        public Builder setSmallIcon(int id) { return this; }
        public Builder setContentTitle(CharSequence t) { return this; }
        public Builder setContentText(CharSequence t) { return this; }
        public Builder setProgress(int m, int p, boolean i) { return this; }
        public Builder setOngoing(boolean o) { return this; }
        public Builder setOnlyAlertOnce(boolean o) { return this; }
        public Builder setContentIntent(PendingIntent p) { return this; }
        public Builder addAction(Action a) { return this; }
        public Notification build() { return new Notification(); }
    }
    public static class Action {
        public static class Builder {
            public Builder(Icon i, CharSequence t, PendingIntent p) {}
            public Action build() { return new Action(); }
        }
    }
}
""",
    "android/app/NotificationChannel.java": """
package android.app;
public class NotificationChannel {
    public NotificationChannel(String id, CharSequence name, int imp) {}
}
""",
    "android/app/NotificationManager.java": """
package android.app;
public class NotificationManager {
    public static final int IMPORTANCE_LOW = 2;
    public int cancelCalls;
    public void createNotificationChannel(NotificationChannel c) {}
    public void notify(int id, Notification n) {}
    public void cancel(int id) { cancelCalls++; }
}
""",
    "android/app/PendingIntent.java": """
package android.app;
import android.content.Context;
import android.content.Intent;
public class PendingIntent {
    public static final int FLAG_IMMUTABLE = 1;
    public static PendingIntent getActivity(Context c, int r, Intent i, int f) { return new PendingIntent(); }
    public static PendingIntent getService(Context c, int r, Intent i, int f) { return new PendingIntent(); }
}
""",
    "android/app/Service.java": """
package android.app;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
public abstract class Service extends Context {
    public static final int START_NOT_STICKY = 2;
    public static final int STOP_FOREGROUND_REMOVE = 1;
    public int stopSelfCalls;
    public void startForeground(int id, Notification n) {}
    public void startForeground(int id, Notification n, int type) {}
    public void stopForeground(int flags) {}
    public void stopSelf() { stopSelfCalls++; }
    protected void attachBaseContext(Context base) {}
    public int onStartCommand(Intent intent, int flags, int startId) { return START_NOT_STICKY; }
    public void onTimeout(int startId, int fgsType) {}
    public abstract IBinder onBind(Intent intent);
}
""",
    "android/content/ComponentName.java": """
package android.content;
public class ComponentName {}
""",
    "android/content/Context.java": """
package android.content;
import android.app.NotificationManager;
import android.net.wifi.WifiManager;
import android.os.PowerManager;
import java.io.File;
public class Context {
    public PowerManager pm;
    public WifiManager wm;
    public NotificationManager nm = new NotificationManager();
    public String getString(int id) { return ""; }
    public String getString(int id, Object... args) { return ""; }
    public File getFilesDir() { return new File("."); }
    public ComponentName startService(Intent i) { return new ComponentName(); }
    @SuppressWarnings("unchecked")
    public <T> T getSystemService(Class<T> cls) {
        if (cls == PowerManager.class) return (T) pm;
        if (cls == WifiManager.class) return (T) wm;
        if (cls == NotificationManager.class) return (T) nm;
        return null;
    }
}
""",
    "android/content/Intent.java": """
package android.content;
import android.net.Uri;
public class Intent {
    public static final int FLAG_GRANT_READ_URI_PERMISSION = 1;
    public static final int FLAG_ACTIVITY_CLEAR_TOP = 2;
    public static final int FLAG_ACTIVITY_SINGLE_TOP = 4;
    private String action;
    private Uri data;
    public Intent(Context c, Class<?> cls) {}
    public Intent setAction(String a) { this.action = a; return this; }
    public String getAction() { return action; }
    public Intent setData(Uri u) { this.data = u; return this; }
    public Uri getData() { return data; }
    public Intent addFlags(int f) { return this; }
    public Intent putExtra(String k, String v) { return this; }
    public Intent putExtra(String k, boolean v) { return this; }
    public String getStringExtra(String k) { return ""; }
    public boolean getBooleanExtra(String k, boolean def) { return def; }
}
""",
    "android/content/pm/ServiceInfo.java": """
package android.content.pm;
public class ServiceInfo {
    public static final int FOREGROUND_SERVICE_TYPE_DATA_SYNC = 1;
}
""",
    "android/graphics/drawable/Icon.java": """
package android.graphics.drawable;
import android.content.Context;
public class Icon {
    public static Icon createWithResource(Context c, int id) { return new Icon(); }
}
""",
    "android/net/Uri.java": """
package android.net;
public class Uri {}
""",
    "android/net/wifi/WifiManager.java": """
package android.net.wifi;
public class WifiManager {
    public static final int WIFI_MODE_FULL_HIGH_PERF = 3;
    public boolean throwOnAcquire;
    public WifiLock lastLock;
    public WifiLock createWifiLock(int mode, String tag) {
        lastLock = new WifiLock(throwOnAcquire);
        return lastLock;
    }
    public static class WifiLock {
        private final boolean fail;
        private boolean held;
        public int releaseCalls;
        WifiLock(boolean fail) { this.fail = fail; }
        public void acquire() {
            if (fail) throw new SecurityException("wifi lock denied");
            held = true;
        }
        public boolean isHeld() { return held; }
        public void release() { held = false; releaseCalls++; }
    }
}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static final class VERSION { public static final int SDK_INT = 35; }
    public static final class VERSION_CODES { public static final int Q = 29; }
}
""",
    "android/os/Handler.java": """
package android.os;
import java.util.concurrent.CountDownLatch;
public class Handler {
    public volatile CountDownLatch postLatch;
    public Handler(Looper l) {}
    public boolean post(Runnable r) {
        r.run();
        CountDownLatch l = postLatch;
        if (l != null) l.countDown();
        return true;
    }
    public boolean postDelayed(Runnable r, long ms) { return true; }
    public void removeCallbacks(Runnable r) {}
}
""",
    "android/os/IBinder.java": """
package android.os;
public interface IBinder {}
""",
    "android/os/Looper.java": """
package android.os;
public class Looper {
    public static Looper getMainLooper() { return new Looper(); }
}
""",
    "android/os/PowerManager.java": """
package android.os;
public class PowerManager {
    public static final int PARTIAL_WAKE_LOCK = 1;
    public WakeLock lastLock;
    public WakeLock newWakeLock(int flags, String tag) {
        lastLock = new WakeLock();
        return lastLock;
    }
    public static class WakeLock {
        private boolean held;
        public int releaseCalls;
        public void acquire() { held = true; }
        public boolean isHeld() { return held; }
        public void release() { held = false; releaseCalls++; }
    }
}
""",
    "android/os/SystemClock.java": """
package android.os;
public class SystemClock {
    public static long uptimeMillis() { return 1000L; }
}
""",
    "android/util/Log.java": """
package android.util;
public class Log {
    public static int w(String tag, String msg, Throwable t) { return 0; }
}
""",
    "android/widget/Toast.java": """
package android.widget;
import android.content.Context;
public class Toast {
    public static final int LENGTH_LONG = 1;
    public static Toast makeText(Context c, int resId, int dur) { return new Toast(); }
    public void show() {}
}
""",
    "dev/idroid/panel/R.java": """
package dev.idroid.panel;
public final class R {
    public static final class drawable { public static final int ic_launcher_monochrome = 1; }
    public static final class string {
        public static final int staging_failed = 1;
        public static final int staging_changed = 2;
        public static final int staging_cleared = 3;
        public static final int staging_working = 4;
        public static final int notification_channel = 5;
        public static final int local_install = 6;
        public static final int firmware_progress = 7;
        public static final int firmware_speed = 8;
        public static final int firmware_title = 9;
        public static final int notification_title_install = 10;
        public static final int notification_title = 11;
        public static final int local_cancel = 12;
        public static final int firmware_pause = 13;
    }
}
""",
    "dev/idroid/panel/AppLanguage.java": """
package dev.idroid.panel;
import android.content.Context;
final class AppLanguage { static Context wrap(Context c) { return c; } }
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
import java.io.File;
enum Device {
    PHONE;
    final String model = "iPhone";
    static Device current(Context c) { return PHONE; }
    String key() { return model; }
    File home(Context c) { return c.getFilesDir(); }
    CharSequence words(String s) { return s; }
}
""",
    "dev/idroid/panel/FirmwareDownload.java": """
package dev.idroid.panel;
import android.content.Context;
final class FirmwareDownload {
    enum Phase { IDLE, WAITING, DOWNLOADING, DONE }
    static final class Status {
        long done;
        double speed;
        boolean metered;
        Phase phase = Phase.IDLE;
    }
    static final Status status = new Status();
    FirmwareDownload(Context c, boolean anyNet) {}
    static boolean downloaded(Context c) { return true; }
    static long total(Context c) { return 100L; }
    void run() {}
    void stop() {}
}
""",
    "dev/idroid/panel/FirmwareInstall.java": """
package dev.idroid.panel;
import android.content.Context;
import android.net.Uri;
final class FirmwareInstall {
    static final class Status { long done; int step; }
    static final Status status = new Status();
    FirmwareInstall(Context c) {}
    FirmwareInstall(Context c, Uri local) {}
    static long total() { return 100L; }
    static String stepText(Context c, int s) { return ""; }
    static String progressDetail(Context c) { return ""; }
    void run() {}
    void stop() {}
}
""",
    "dev/idroid/panel/FirmwareStaging.java": """
package dev.idroid.panel;
import java.io.File;
import java.io.IOException;
final class FirmwareStaging { static void clear(File home) throws IOException {} }
""",
    "dev/idroid/panel/Kernel.java": """
package dev.idroid.panel;
import android.content.Context;
final class Kernel { static boolean hasFirmware(Context c) { return true; } }
""",
    "dev/idroid/panel/Setup.java": """
package dev.idroid.panel;
import android.content.Context;
final class Setup {
    static String waitingForWifi(Context c) { return ""; }
    static String bytes(long b) { return ""; }
    static String duration(Context c, long s) { return ""; }
}
""",
    "dev/idroid/panel/SetupActivity.java": """
package dev.idroid.panel;
public class SetupActivity {}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.content.Intent;
import android.net.wifi.WifiManager;
import android.os.Handler;
import android.os.PowerManager;
import java.lang.reflect.Field;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public class DownloadServiceLocksHarness {
    public static void main(String[] args) throws Exception {
        // 1. If WifiLock.acquire() throws, wake lock must be released and running cleared.
        DownloadService svc1 = new DownloadService();
        svc1.pm = new PowerManager();
        svc1.wm = new WifiManager();
        svc1.wm.throwOnAcquire = true;
        boolean threw = false;
        try {
            svc1.onStartCommand(new Intent(svc1, DownloadService.class).setAction(DownloadService.START), 0, 1);
        } catch (SecurityException expected) {
            threw = true;
        }
        if (!threw) throw new AssertionError("expected SecurityException from wifi.acquire()");
        if (DownloadService.running()) throw new AssertionError("running remained set after acquire failure");
        if (svc1.pm.lastLock == null || svc1.pm.lastLock.isHeld() || svc1.pm.lastLock.releaseCalls != 1) {
            throw new AssertionError("wake lock was not released on wifi.acquire() failure");
        }
        if (svc1.stopSelfCalls != 1) throw new AssertionError("expected stopSelf() on rollback");

        // 2. Null PowerManager and WifiManager must not throw NPE during run or finish.
        DownloadService svc2 = new DownloadService();
        svc2.pm = null;
        svc2.wm = null;
        Field mainField = DownloadService.class.getDeclaredField("main");
        mainField.setAccessible(true);
        Handler main = (Handler) mainField.get(svc2);
        CountDownLatch done = new CountDownLatch(1);
        main.postLatch = done;
        svc2.onStartCommand(new Intent(svc2, DownloadService.class).setAction(DownloadService.START), 0, 2);
        if (!done.await(5, TimeUnit.SECONDS)) {
            throw new AssertionError("worker did not complete with null PowerManager/WifiManager");
        }
        if (DownloadService.running()) throw new AssertionError("running not cleared after worker exit");
    }
}
"""


class DownloadServiceLocksTest(unittest.TestCase):
    def test_download_service_lock_rollback_and_null_managers(self):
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
            harness = src / "dev/idroid/panel/DownloadServiceLocksHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(DL_SERVICE)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.DownloadServiceLocksHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
