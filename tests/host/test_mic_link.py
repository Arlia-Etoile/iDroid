# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify MicLink retries EINTR in poll/read and ignores EINTR in non-blocking write."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_video_decoder_link import PANEL, write_stub

STUBS = {
    "android.Manifest": """
        public static final class permission {
            public static final String RECORD_AUDIO = "android.permission.RECORD_AUDIO";
        }
    """,
    "android.app.Activity": "extends android.content.Context public void requestPermissions(String[] p, int r) {}",
    "android.content.Context": """
        public SharedPreferences getSharedPreferences(String name, int mode) { return null; }
        public int checkSelfPermission(String perm) { return 0; }
    """,
    "android.content.SharedPreferences": """
        public boolean getBoolean(String k, boolean d) { return true; }
        public Editor edit() { return null; }
        public interface Editor {
            Editor putBoolean(String k, boolean v);
            void apply();
        }
    """,
    "android.content.pm.PackageManager": "public static final int PERMISSION_GRANTED = 0;",
    "android.media.AudioFormat": """
        public static final int CHANNEL_IN_MONO = 16;
        public static final int ENCODING_PCM_16BIT = 2;
    """,
    "android.media.MediaRecorder": """
        public static final class AudioSource {
            public static final int VOICE_RECOGNITION = 6;
        }
    """,
    "android.media.AudioRecord": """
        public static final int RECORDSTATE_RECORDING = 3;
        public static final int READ_NON_BLOCKING = 1;
        public static volatile int instances;
        public static volatile int released;
        public static volatile int reads;
        public AudioRecord(int src, int rate, int ch, int fmt, int buf) { instances++; }
        public static int getMinBufferSize(int rate, int ch, int fmt) { return 3840; }
        public void startRecording() {}
        public int getRecordingState() { return RECORDSTATE_RECORDING; }
        public int getAudioSessionId() { return 1; }
        public int read(short[] buf, int off, int len, int mode) {
            reads++;
            for (int i = 0; i < 48; i++) buf[off + i] = 800;
            return 48;
        }
        public void release() { released++; }
    """,
    "android.media.audiofx.AudioEffect": "public static final int SUCCESS = 0;",
    "android.media.audiofx.AcousticEchoCanceler": """
        public static boolean isAvailable() { return false; }
        public static AcousticEchoCanceler create(int session) { return null; }
        public int setEnabled(boolean e) { return 0; }
        public void release() {}
    """,
    "android.os.SystemClock": """
        public static long elapsedRealtime() { return System.nanoTime() / 1_000_000L; }
    """,
    "android.system.ErrnoException": """
        public final int errno;
        public ErrnoException(String fn, int errno) { super(fn + ":" + errno); this.errno = errno; }
    """,
    "android.system.OsConstants": """
        public static final int EINTR = 4;
        public static final int EAGAIN = 11;
        public static final int EEXIST = 17;
        public static final int ENOENT = 2;
        public static final int O_RDWR = 2;
        public static final int O_CLOEXEC = 0x80000;
        public static final int O_NOFOLLOW = 0x20000;
        public static final int O_NONBLOCK = 0x800;
        public static final int POLLIN = 1;
        public static final int POLLHUP = 16;
        public static boolean S_ISFIFO(int mode) { return true; }
    """,
    "android.system.StructPollfd": """
        public java.io.FileDescriptor fd;
        public short events;
        public short revents;
    """,
    "android.system.StructStat": """
        public final int st_mode;
        public final int st_uid;
        public final long st_nlink;
        public StructStat(int mode, int uid, long nlink) {
            this.st_mode = mode; this.st_uid = uid; this.st_nlink = nlink;
        }
    """,
    "android.system.Os": """
        public static final java.io.FileDescriptor DEMAND = new java.io.FileDescriptor();
        public static final java.io.FileDescriptor PCM = new java.io.FileDescriptor();
        public static final java.io.FileDescriptor WAKE_R = new java.io.FileDescriptor();
        public static final java.io.FileDescriptor WAKE_W = new java.io.FileDescriptor();
        public static volatile int pollCalls;
        public static volatile Thread lastPollThread;
        public static volatile int pollEintrsLeft;
        public static volatile boolean injectStaleHupOnEintr;
        public static volatile int nonEintrPollErrno;
        public static volatile java.util.concurrent.CountDownLatch wakePollLatch;
        public static volatile java.util.concurrent.CountDownLatch writeDoneLatch;
        public static volatile boolean stopAfterEintr;
        public static volatile Runnable onEintr;
        public static volatile int demandReadCalls;
        public static volatile int demandReadEintrsLeft;
        public static volatile boolean provideDemandByte;
        public static volatile int writeCalls;
        public static volatile int writeEintrsLeft;
        public static final java.util.List<Integer> writeLens =
                java.util.Collections.synchronizedList(new java.util.ArrayList<Integer>());
        public static void reset() {
            pollCalls = 0; lastPollThread = null; pollEintrsLeft = 0; injectStaleHupOnEintr = false;
            nonEintrPollErrno = 0; wakePollLatch = null; writeDoneLatch = null;
            stopAfterEintr = false; onEintr = null;
            demandReadCalls = 0; demandReadEintrsLeft = 0; provideDemandByte = false;
            writeCalls = 0; writeEintrsLeft = 0; writeLens.clear();
        }
        public static int getuid() { return 1000; }
        public static void mkfifo(String path, int mode) throws ErrnoException {}
        public static void remove(String path) throws ErrnoException {}
        public static StructStat lstat(String path) throws ErrnoException { return new StructStat(0600, 1000, 1); }
        public static StructStat fstat(java.io.FileDescriptor fd) throws ErrnoException {
            return new StructStat(0600, 1000, 1);
        }
        public static java.io.FileDescriptor[] pipe() throws ErrnoException {
            return new java.io.FileDescriptor[]{WAKE_R, WAKE_W};
        }
        public static java.io.FileDescriptor open(String path, int flags, int mode) throws ErrnoException {
            return path.endsWith("mic-demand.fifo") ? DEMAND : PCM;
        }
        public static void close(java.io.FileDescriptor fd) throws ErrnoException {}
        public static int poll(StructPollfd[] fds, int timeoutMs) throws ErrnoException {
            lastPollThread = Thread.currentThread();
            int n = ++pollCalls;
            if (nonEintrPollErrno != 0) throw new ErrnoException("poll", nonEintrPollErrno);
            if (pollEintrsLeft > 0) {
                pollEintrsLeft--;
                if (injectStaleHupOnEintr) fds[1].revents = (short) OsConstants.POLLHUP;
                if (onEintr != null) onEintr.run();
                throw new ErrnoException("poll", OsConstants.EINTR);
            }
            if (injectStaleHupOnEintr && fds[1].revents != 0) {
                throw new AssertionError("stale revents not cleared before poll retry");
            }
            if (provideDemandByte) {
                fds[0].revents = (short) OsConstants.POLLIN;
                fds[1].revents = 0;
                return 1;
            }
            java.util.concurrent.CountDownLatch l = wakePollLatch;
            if (l != null) {
                try { l.await(2, java.util.concurrent.TimeUnit.SECONDS); } catch (InterruptedException ignored) {}
            }
            fds[1].revents = (short) OsConstants.POLLHUP;
            return 1;
        }
        public static int read(java.io.FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
            if (fd == DEMAND) {
                demandReadCalls++;
                if (demandReadCalls == 1) return 0; // initial backlog drain
                if (demandReadEintrsLeft > 0) {
                    demandReadEintrsLeft--;
                    throw new ErrnoException("read", OsConstants.EINTR);
                }
                if (provideDemandByte) {
                    provideDemandByte = false;
                    buf[off] = 1;
                    return 1;
                }
                throw new ErrnoException("read", OsConstants.EAGAIN);
            }
            return 0;
        }
        public static int write(java.io.FileDescriptor fd, byte[] buf, int off, int len) throws ErrnoException {
            if (fd != PCM) return len;
            writeCalls++;
            if (writeEintrsLeft > 0) {
                writeEintrsLeft--;
                throw new ErrnoException("write", OsConstants.EINTR);
            }
            writeLens.add(len);
            if (writeLens.size() >= 2 && writeDoneLatch != null) writeDoneLatch.countDown();
            return len;
        }
    """,
    "android.util.Log": """
        public static volatile int warnings;
        public static int w(String tag, String msg) { warnings++; return 0; }
        public static int w(String tag, String msg, Throwable tr) { warnings++; return 0; }
    """,
}

PANEL_STUBS = {
    "Device": """
        IPHONE, MAC;
        public boolean iphone() { return this == IPHONE; }
        public java.io.File home(android.content.Context c) { return new java.io.File("."); }
        public static Device current(android.content.Context c) { return IPHONE; }
    """,
    "MainActivity": """
        extends android.content.Context
        public android.content.SharedPreferences getSharedPreferences(String name, int mode) {
            return new android.content.SharedPreferences();
        }
        public int checkSelfPermission(String perm) { return 0; }
    """,
}

DRIVER = """package dev.idroid.panel;
import android.media.AudioRecord;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public class Probe {
    static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    static void waitStopped() throws InterruptedException {
        Thread.sleep(80);
    }

    public static void main(String[] args) throws Exception {
        // 1. EINTR during idle poll clears stale revents and retries without warning or pipe teardown.
        Os.reset(); Log.warnings = 0; AudioRecord.instances = 0; AudioRecord.released = 0;
        Os.pollEintrsLeft = 2;
        Os.injectStaleHupOnEintr = true;
        Os.provideDemandByte = true;
        Os.demandReadEintrsLeft = 2;
        Os.writeEintrsLeft = 1;
        Os.writeDoneLatch = new CountDownLatch(1);
        MicLink mic = new MicLink(new MainActivity());
        mic.focus(true);
        check(Os.writeDoneLatch.await(3, TimeUnit.SECONDS),
                "expected recording writes to continue across EINTR; warnings=" + Log.warnings
                + " pollCalls=" + Os.pollCalls + " demandReadCalls=" + Os.demandReadCalls
                + " writeCalls=" + Os.writeCalls + " instances=" + AudioRecord.instances);
        mic.focus(false);
        waitStopped();
        check(Log.warnings == 0, "unexpected MicLink warning across EINTR: " + Log.warnings);
        check(Os.pollCalls >= 3, "expected idle poll retry after 2 EINTRs, got " + Os.pollCalls);
        check(Os.demandReadCalls >= 4, "expected demand read retry after 2 EINTRs, got " + Os.demandReadCalls);
        check(AudioRecord.instances == 1, "expected single AudioRecord instance, got " + AudioRecord.instances);
        check(Os.writeCalls >= 3, "expected write to survive EINTR, got " + Os.writeCalls);
        // First successful write after the EINTR'd write must still carry the 10ms silence prefix (1920 + 48*4 = 2112).
        check(Os.writeLens.get(0) == 2112, "expected prefix preserved after write EINTR, got " + Os.writeLens.get(0));
        check(Os.writeLens.get(1) == 192, "expected second write without prefix (48*4), got " + Os.writeLens.get(1));

        // 2. EINTR arriving after focus(false) must exit promptly instead of re-entering poll.
        Os.reset(); Log.warnings = 0;
        CountDownLatch eintrSeen = new CountDownLatch(1);
        MicLink mic2 = new MicLink(new MainActivity());
        Os.pollEintrsLeft = 1;
        Os.onEintr = () -> { mic2.focus(false); eintrSeen.countDown(); };
        mic2.focus(true);
        check(eintrSeen.await(3, TimeUnit.SECONDS), "expected EINTR during poll in case 2");
        Thread worker2 = Os.lastPollThread;
        check(worker2 != null, "expected poll worker thread in case 2");
        worker2.join(3000);
        check(!worker2.isAlive(), "expected poll worker thread to exit after focus(false)");
        check(Os.pollCalls == 1, "expected poll loop to exit after focus(false), got " + Os.pollCalls);
        check(Log.warnings == 0, "expected no warning when stopped on EINTR, got " + Log.warnings);

        // 3. Non-EINTR poll errors still surface through serve() warning path.
        Os.reset(); Log.warnings = 0;
        MicLink mic3 = new MicLink(new MainActivity());
        Os.nonEintrPollErrno = 5; // EIO
        mic3.focus(true);
        long deadline3 = System.nanoTime() + TimeUnit.SECONDS.toNanos(3);
        while (Log.warnings == 0 && System.nanoTime() < deadline3) {
            Thread.sleep(10);
        }
        mic3.focus(false);
        Thread worker3 = Os.lastPollThread;
        if (worker3 != null) worker3.join(3000);
        check(Log.warnings >= 1, "expected warning on non-EINTR poll error");

        System.out.println("mic_link_eintr: ok");
    }
}
"""


class MicLinkTest(unittest.TestCase):
    def test_eintr_handling(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, body in STUBS.items():
                if name == "android.system.ErrnoException":
                    p = root / "android/system"
                    p.mkdir(parents=True, exist_ok=True)
                    (p / "ErrnoException.java").write_text(
                        "package android.system;\n"
                        "public final class ErrnoException extends Exception {\n"
                        + body + "\n}\n",
                        encoding="utf-8",
                    )
                elif name == "android.app.Activity":
                    first, rest = body.lstrip().split(" ", 1)
                    parent, rest = rest.split(" ", 1)
                    p = root / "android/app"
                    p.mkdir(parents=True, exist_ok=True)
                    (p / "Activity.java").write_text(
                        f"package android.app;\n"
                        f"public class Activity {first} {parent} {{\n{rest}\n}}\n",
                        encoding="utf-8",
                    )
                else:
                    write_stub(root, name, body)
            pkg = root / "dev/idroid/panel"
            pkg.mkdir(parents=True, exist_ok=True)
            for cls, body in PANEL_STUBS.items():
                kind = "enum" if cls == "Device" else "class"
                extends = ""
                if body.lstrip().startswith("extends "):
                    first, rest = body.lstrip().split("\n", 1)
                    extends = " " + first.strip()
                    body = rest
                (pkg / f"{cls}.java").write_text(
                    f"package dev.idroid.panel; public {kind} {cls}{extends} {{\n{body}\n}}\n",
                    encoding="utf-8",
                )
            (root / "Probe.java").write_text(DRIVER, encoding="utf-8")
            subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp,
                 *map(str, root.rglob("*.java")), str(PANEL / "MicLink.java")],
                check=True, timeout=30,
            )
            run = subprocess.run(
                ["java", "-cp", tmp, "dev.idroid.panel.Probe"],
                check=True, capture_output=True, text=True, timeout=15,
            )
            self.assertIn("mic_link_eintr: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
