# SPDX-License-Identifier: GPL-3.0-or-later
"""Let real child processes end under Kernel's end watchers and look at who is told of what."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PANEL = ROOT / "app/src/dev/idroid/panel"


def block(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


REAL = [
    "interface EndListener ",
    "enum End ",
    "static End takeEnd(",
    "private static void watchEnd(",
    "static final class DisplayFailure ",
    "static DisplayFailure displayFailure(",
    "private static void watchDisplay(",
    "private static synchronized void displayEnded(",
    "private static synchronized boolean guestEnded(",
    "private static synchronized void guestFailed(",
    "private static void watchReattached(",
    "private static final class Reattached ",
    "static void shown(",
    "private static boolean runsWithoutHandle(",
    "private static void reattach(",
    "static synchronized void shutdown(",
    "private static void powerOff(",
    "private static void stopDevice(",
    "static synchronized void restartPhone(",
]

STUBS = {
    "android/content/Context.java": "package android.content; public class Context {}",
    "android/util/Log.java": """package android.util;
        public class Log {
            public static int i(String t, String m) { return 0; }
            public static int e(String t, String m) { return 0; }
            public static int w(String t, String m) { return 0; }
        }""",
    "android/os/SystemClock.java": """package android.os;
        public class SystemClock {
            public static long elapsedRealtime() { return System.nanoTime() / 1000000; }
            public static volatile boolean held;  // a watcher between two looks
            public static void sleep(long ms) {
                try { do Thread.sleep(Math.min(ms, 5)); while (held); } catch (InterruptedException e) { throw new AssertionError(e); }
            }
        }""",
    "dev/idroid/panel/Stubs.java": """package dev.idroid.panel;
        import android.content.Context;
        class BackgroundService { static volatile boolean running; static void stop() { running = false; } }
        class WifiLink { static void stop() {} }
        class NativeStopwatch { static void stop() {} }
        class Gpu { static final String HOST = "host"; }
        class LogShare {
            static final String LOST_GPU = "lost";
            static void saveTail(java.io.File dir, String src, String dst) { Kernel.did.add("saved"); }
        }
        class ExitReport { static void finish() {} }
        class TorchLink { static void turnOff() {} }
        class HomeReady { static volatile boolean marker; static boolean isSince(Context c, long ms) { return marker; } }
        enum Device { PHONE, WATCH; static Device now = PHONE; static Device current(Context c) { return now; }
            boolean iphone() { return this == PHONE; } }""",
}

KERNEL = r"""package dev.idroid.panel;
import android.content.Context;
import android.os.SystemClock;
import android.util.Log;
import java.io.File;
import java.nio.file.Files;
import java.util.List;

final class Kernel {
    static final String TAG = "test";
    static final int HALT_STATUS = 'H', RESTART_STATUS = 'R';
    static Process process;
    static boolean shuttingDown;
    static DisplayFailure failedDisplay;
    enum State { RUNNING, FAILED }
    static State bootResult = State.RUNNING;
    static final long PHANTOM_SETTLE_MS = 10;
    static File home(Context c) { return null; }
    static final java.util.EnumMap<Device, BootWait.DisplayRecovery> displayRecovery =
            new java.util.EnumMap<>(Device.class);
    static volatile int generation;
    static final Object bootLock = new Object(), exitLock = new Object();
    static int analyzedBoot, phantomKilledBoot;
    static volatile BootStats stats;
    static Reattached reattached;
    static volatile boolean reattachedCpu;
    static volatile int shownBoot = -1;
    static String activeMacPanelSpec;
    static File lastMacPanelFile;
    static volatile EndListener onEnd;

    // What the watchers do to the system, in order.
    static final List<String> did = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
    static volatile boolean phantomKill, launchd, question;
    static volatile Runnable meanwhile;
    static void closeVideo() {}
    static boolean hasFirmware(Context c) { return true; }
    static void switchTo(Context c, Device d) { did.add("switch"); }
    static void stopForBoot(Context c) { did.add("shutdown, the companion too"); }
    static void awaitPanelGone(Context c) { did.add("await"); }
    static State boot(Context c) { did.add("boot"); return bootResult; }
    static void killAll(boolean others, boolean watch) { did.add("kill " + others + " " + watch); }
    static String why(Context c) { return "why"; }
    static boolean inspectUnexpectedExit(Context c, Process p, int boot, int status) {
        if (meanwhile != null) meanwhile.run();
        return phantomKill;
    }
    // launchd is 42. A child of its, 43, outlives it and answers the panel.
    static boolean panelAnswers(Context c) { return true; }
    static long[] findInitialIkernelIdentity(Context c) { return launchd ? new long[]{42, 7} : new long[]{43, 8}; }
    static boolean initialIkernelAlive(int pid, long start) { return pid == 43 || launchd; }

    __REAL__

    static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what + ": " + did); }

    static Process start(String script) throws Exception {
        synchronized (Kernel.class) {
            did.clear();
            BackgroundService.running = true;
            HomeReady.marker = phantomKill = false;
            meanwhile = null;
            stats = new BootStats(1, 0);
            return process = new ProcessBuilder("/bin/sh", "-c", "read line; " + script).start();
        }
    }

    static void end(Process p) throws Exception { p.getOutputStream().write('\n'); p.getOutputStream().close(); }

    // Every watcher publishes that it looked at its boot; what follows needs the class's lock.
    static void settled(int boot) throws Exception {
        synchronized (exitLock) {
            long until = System.nanoTime() + 5_000_000_000L;
            while (analyzedBoot < boot) {
                check(System.nanoTime() < until, "no watcher for boot " + boot);
                exitLock.wait(100);
            }
        }
        for (Thread t : Thread.getAllStackTraces().keySet()) if (t.getName().startsWith("ikernel-")) t.join(5000);
    }

    /** A boot whose first process ends with `script`, after `between` ran beside it. */
    static void run(File marker, String script, Runnable between, String... expected) throws Exception {
        Process p = start(script);
        int boot;
        synchronized (bootLock) { boot = ++generation; }
        watchEnd(new Context(), p, marker, boot);
        between.run();
        end(p);
        settled(boot);
        check(did.equals(java.util.Arrays.asList(expected)), script + ", expected " + java.util.Arrays.asList(expected));
    }

    static void reattached(File marker, Runnable between, String... expected) throws Exception {
        synchronized (Kernel.class) {
            did.clear();
            BackgroundService.running = launchd = true;
            HomeReady.marker = false;
            process = null;
            stats = null;
            reattachedCpu = true;
            check(runsWithoutHandle(new Context()), "a running system was not found");
            reattach(new Context(), marker);
        }
        between.run();
        launchd = false;
        for (Thread t : Thread.getAllStackTraces().keySet()) if (t.getName().startsWith("ikernel-")) t.join(5000);
        check(did.equals(java.util.Arrays.asList(expected)), "reattached, expected " + java.util.Arrays.asList(expected));
    }

    static void display(File marker, Runnable between, String... expected) throws Exception {
        Process child = start("exit 0");
        Process host = new ProcessBuilder("/bin/sh", "-c", "read line; exit 137").start();
        try {
            watchDisplay(new Context(), host, child, marker, ++generation);
            between.run();
            end(host);
            for (Thread t : Thread.getAllStackTraces().keySet())
                if (t.getName().equals("gpu-host-end")) t.join(5000);
            check(did.equals(java.util.Arrays.asList(expected)), "GPU host exit");
        } finally {
            host.destroyForcibly();
            child.destroyForcibly();
            Files.deleteIfExists(marker.toPath());
        }
    }

    static void restarted(String... expected) {
        did.clear();
        restartPhone(new Context());
        check(did.equals(java.util.Arrays.asList(expected)), "the app's restart, expected " + java.util.Arrays.asList(expected));
    }

    static void mark(File marker, String word) {
        try {
            Files.write(marker.toPath(), word.getBytes("US-ASCII"));
        } catch (java.io.IOException e) {
            throw new AssertionError(e);
        }
    }

    public static void main(String[] args) throws Exception {
        File marker = new File(args[0], "ikernel.reboot");
        Runnable nothing = () -> {};
        EndListener activity = new EndListener() {
            @Override public void onEnd(boolean restart) { did.add(restart ? "restarted" : "off"); }
            @Override public boolean asksFirst() { return question; }
            @Override public void onFailure(boolean ran, boolean phantom, String why) {
                did.add((ran ? "stopped" : "did not start") + (phantom ? ", phantom" : ", " + why));
            }
        };
        onEnd = activity;

        run(marker, "exit 5", nothing, "did not start, why", "kill true false");
        check(!BackgroundService.running && process != null, "the service outlived iOS, or the handle did not");
        run(marker, "exit 0", nothing, "did not start, why", "kill true false");
        run(marker, "kill -9 $$", () -> stats.show(), "stopped, why", "kill true false");
        run(marker, "kill -9 $$", () -> HomeReady.marker = true, "stopped, why", "kill true false");
        run(marker, "exit 5", () -> phantomKill = true, "did not start, phantom", "kill true false");
        Device.now = Device.WATCH;
        run(marker, "exit 5", nothing, "did not start, why", "kill false true");
        Device.now = Device.PHONE;

        // iOS asked for it, in the file or in launchd's status.
        run(marker, "exit 72", nothing, "shutdown, the companion too", "off");
        run(marker, "exit 82", nothing, "shutdown, the companion too", "await", "restarted");
        run(marker, "exit 1", () -> mark(marker, "halt\n"), "shutdown, the companion too", "off");
        check(!marker.exists(), "the marker was left to the next boot");

        // The user asked for it: the system was switched off, or another boot took its place ...
        run(marker, "exit 137", () -> { synchronized (Kernel.class) { process = null; } });
        run(marker, "exit 137", () -> { synchronized (bootLock) { ++generation; } });
        check(BackgroundService.running, "an earlier boot's end stopped the service of this one");
        // ... or did so while the end was still being looked at.
        run(marker, "exit 137", () -> meanwhile = () -> { synchronized (bootLock) { ++generation; } });

        // No activity: nothing to say, and the next one boots. A restart boots here.
        onEnd = null;
        run(marker, "exit 5", nothing, "kill true false");
        check(!BackgroundService.running, "the service outlived iOS in the background");
        run(marker, "exit 82", nothing, "shutdown, the companion too", "await", "boot");
        // The app's own restart boots here too, unless the activity has a question to ask first.
        restarted("switch", "boot");
        onEnd = activity;
        restarted("switch", "boot");
        question = true;
        restarted("switch");
        question = false;

        // A system an earlier app process booted has no handle, and had come up.
        // What it left behind goes, and the watch that runs beside a phone stays.
        reattached(marker, () -> HomeReady.marker = true, "stopped, why", "kill true false", "await");
        check(!BackgroundService.running, "the service outlived a reattached iOS");
        check(!reattachedCpu, "the display renderer outlived a reattached iOS");
        reattached(marker, () -> shown(), "stopped, why", "kill true false", "await");
        // The app process was made anew while iOS was still starting.
        reattached(marker, nothing, "did not start, why", "kill true false", "await");
        Device.now = Device.WATCH;
        reattached(marker, () -> shown(), "stopped, why", "kill false true", "await");
        Device.now = Device.PHONE;
        // The panel comes back while the system runs: the same watcher goes on, and knows what was shown.
        reattached(marker, () -> {
            synchronized (Kernel.class) {
                shown();
                int before = generation;
                reattach(new Context(), marker);
                check(generation == before, "a reconnect replaced the watcher");
            }
        }, "stopped, why", "kill true false", "await");
        // It comes back between launchd's end and the watcher's next look: no child is taken for launchd.
        reattached(marker, () -> {
            SystemClock.held = true;
            try { Thread.sleep(50); } catch (InterruptedException e) { throw new AssertionError(e); }
            synchronized (Kernel.class) {
                launchd = false;
                check(!runsWithoutHandle(new Context()), "what launchd left behind was taken for iOS");
                SystemClock.held = false;
            }
        }, "did not start, why", "kill true false", "await");
        // Switched off, with no word to the watcher.
        reattached(marker, () -> shutdown(new Context()), "shutdown, the companion too");
        reattached(marker, () -> mark(marker, "restart\n"), "shutdown, the companion too", "await", "restarted");
        reattached(marker, () -> { synchronized (bootLock) { ++generation; } });
        onEnd = activity;
        display(marker, () -> mark(marker, "halt"));
        display(marker, () -> mark(marker, "restart"));
        display(marker, () -> ++generation);
        display(marker, () -> shutdown(new Context()), "shutdown, the companion too");
        display(marker, nothing, "saved", "shutdown, the companion too", "await", "restarted");
        check(BackgroundService.running, "lost foreground service during restart");
        onEnd = null; // replacement host fails before the new Activity attaches
        display(marker, nothing, "saved", "kill true false", "await");
        check(!BackgroundService.running, "service still running after repeated failure");
        DisplayFailure card = displayFailure();
        check(card != null && card.detail.equals("host (137) · lost"), "failure not retained");
        card.leave(true);
        check(displayFailure() == card, "recreation lost failure");
        card.leave(false);
        check(displayFailure() == null, "reopen still blocked");
        onEnd = activity;
        display(marker, nothing, "saved", "kill true false", "await", "did not start, host (137) · lost");
        displayRecovery.clear();
        onEnd = null;
        display(marker, nothing, "saved", "shutdown, the companion too", "await", "boot");
        check(BackgroundService.running, "lost background service without listener");
        check(displayFailure() == null, "failure from an earlier generation");
        bootResult = State.FAILED;
        displayRecovery.clear();
        display(marker, nothing, "saved", "shutdown, the companion too", "await", "boot");
        check(!BackgroundService.running, "failed background restart retained service");
        System.out.println("guest end OK");
    }
}
"""


class GuestEndTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_who_is_told(self):
        source = (PANEL / "Kernel.java").read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            files = dict(STUBS)
            files["dev/idroid/panel/Kernel.java"] = KERNEL.replace(
                "__REAL__", "\n\n    ".join(block(source, s) for s in REAL))
            for name, text in files.items():
                path = root / "src" / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8", "-d", str(root / "classes")]
                           + [str(root / "src" / n) for n in files]
                           + [str(PANEL / n) for n in ("BootStats.java", "BootWait.java")], check=True, timeout=60)
            subprocess.run(["java", "-cp", str(root / "classes"), "dev.idroid.panel.Kernel", d], check=True, timeout=60)


if __name__ == "__main__":
    unittest.main()
