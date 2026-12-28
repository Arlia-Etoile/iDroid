# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify VideoDecoderLink preserves replacement socket path on close."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

PURE_SOURCES = [
    "AvcProtocol.java",
    "CameraYuv.java",
    "LocalSocketInput.java",
    "VideoDecoderLink.java",
]

STUBS = {
    "android.graphics.ImageFormat": "public static final int YUV_420_888 = 35, YCBCR_P010 = 54;",
    "android.graphics.Rect": """
        public int left, top, right, bottom;
        public Rect() {}
        public Rect(int l, int t, int r, int b) { left = l; top = t; right = r; bottom = b; }
        public int width() { return right - left; }
        public int height() { return bottom - top; }
    """,
    "android.media.Image": """
        implements AutoCloseable
        public static abstract class Plane {
            public abstract java.nio.ByteBuffer getBuffer();
            public abstract int getRowStride();
            public abstract int getPixelStride();
        }
        public int getWidth() { return 0; }
        public int getHeight() { return 0; }
        public int getFormat() { return 0; }
        public android.graphics.Rect getCropRect() { return new android.graphics.Rect(); }
        public Plane[] getPlanes() { return new Plane[0]; }
        public void close() {}
    """,
    "android.media.MediaFormat": """
        public static final String MIMETYPE_VIDEO_AVC = "video/avc";
        public static final String MIMETYPE_VIDEO_HEVC = "video/hevc";
        public static final String MIMETYPE_VIDEO_VP9 = "video/x-vnd.on2.vp9";
        public static final String MIMETYPE_VIDEO_AV1 = "video/av01";
        public static final String KEY_WIDTH = "w", KEY_HEIGHT = "h", KEY_STRIDE = "stride",
                KEY_SLICE_HEIGHT = "slice", KEY_COLOR_FORMAT = "fmt",
                KEY_LOW_LATENCY = "low", KEY_OPERATING_RATE = "rate",
                KEY_PRIORITY = "prio", KEY_MAX_INPUT_SIZE = "max";
        public static final String KEY_COLOR_STANDARD = "std", KEY_COLOR_RANGE = "range",
                KEY_COLOR_TRANSFER = "xfer", KEY_PROFILE = "profile", KEY_MIME = "mime";
        public static final int COLOR_RANGE_FULL = 1, COLOR_RANGE_LIMITED = 2;
        public MediaFormat() {}
        public MediaFormat(MediaFormat other) {}
        public static MediaFormat createVideoFormat(String m, int w, int h) { return new MediaFormat(); }
        public void setInteger(String k, int v) {}
        public void setString(String k, String v) {}
        public String getString(String k) { return ""; }
        public void setByteBuffer(String k, java.nio.ByteBuffer b) {}
        public int getInteger(String k) { return 0; }
        public boolean containsKey(String k) { return false; }
    """,
    "android.media.MediaCodecInfo": """
        public static class CodecProfileLevel {
            public static final int HEVCProfileMain10 = 2, HEVCProfileMain = 1,
                    VP9Profile2 = 4, VP9Profile0 = 1, AV1ProfileMain10 = 2, AV1ProfileMain8 = 1;
        }
        public static class CodecCapabilities {
            public static final int COLOR_FormatYUV420Flexible = 0x7f420888;
            public static final int COLOR_FormatYUV420Planar = 19;
            public static final int COLOR_FormatYUV420SemiPlanar = 21;
            public static final int COLOR_FormatYUVP010 = 54;
            public int[] colorFormats = new int[0];
            public boolean isFeatureSupported(String f) { return false; }
            public boolean isFormatSupported(MediaFormat f) { return false; }
            public static final String FEATURE_LowLatency = "low-latency";
        }
        public boolean isEncoder() { return false; }
        public boolean isAlias() { return false; }
        public boolean isSoftwareOnly() { return false; }
        public boolean isHardwareAccelerated() { return true; }
        public String getName() { return "hw.decoder"; }
        public String[] getSupportedTypes() { return new String[0]; }
        public CodecCapabilities getCapabilitiesForType(String t) { return new CodecCapabilities(); }
    """,
    "android.media.MediaCodecList": """
        public static final int REGULAR_CODECS = 0;
        public MediaCodecList(int kind) {}
        public MediaCodecInfo[] getCodecInfos() { return new MediaCodecInfo[0]; }
    """,
    "android.media.MediaCodec": """
        public static final int BUFFER_FLAG_END_OF_STREAM = 4, BUFFER_FLAG_CODEC_CONFIG = 2,
                BUFFER_FLAG_KEY_FRAME = 1;
        public static final int INFO_OUTPUT_FORMAT_CHANGED = -2, INFO_TRY_AGAIN_LATER = -1;
        public static class CodecException extends RuntimeException {
            public static final int ERROR_RECLAIMED = 1101;
            public int getErrorCode() { return 0; }
        }
        public static class BufferInfo { public int offset, size, flags; public long presentationTimeUs; }
        public static MediaCodec createByCodecName(String n) throws java.io.IOException { return new MediaCodec(); }
        public static MediaCodec createDecoderByType(String t) throws java.io.IOException { return new MediaCodec(); }
        public void configure(MediaFormat f, Object s, Object c, int flags) {}
        public void start() {}
        public void stop() {}
        public void flush() {}
        public void reset() {}
        public void release() {}
        public java.util.List<String> getSupportedVendorParameters() { return java.util.Collections.emptyList(); }
        public int dequeueInputBuffer(long t) { return -1; }
        public java.nio.ByteBuffer getInputBuffer(int i) { return null; }
        public void queueInputBuffer(int i, int o, int s, long pts, int f) {}
        public int dequeueOutputBuffer(BufferInfo info, long t) { return -1; }
        public Image getOutputImage(int i) { return null; }
        public MediaFormat getOutputFormat() { return new MediaFormat(); }
        public String getName() { return "hw.decoder"; }
        public void releaseOutputBuffer(int i, boolean render) {}
    """,
    "android.net.Credentials": "public int getUid() { return 1000; } public int getPid() { return 42; }",
    "android.net.LocalSocketAddress": """
        public enum Namespace { FILESYSTEM }
        public final String name;
        public LocalSocketAddress(String name, Namespace ns) { this.name = name; }
    """,
    "android.net.LocalSocket": """
        implements java.io.Closeable
        public static final int SOCKET_STREAM = 2;
        public static volatile LocalSocket lastCreated;
        public static volatile String bindTag = "v1";
        public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        public LocalSocket(int type) { lastCreated = this; }
        public void bind(LocalSocketAddress addr) throws java.io.IOException {
            java.io.File f = new java.io.File(addr.name);
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
                out.write(bindTag.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
        }
        public java.io.FileDescriptor getFileDescriptor() { return fd; }
        public Credentials getPeerCredentials() throws java.io.IOException { return new Credentials(); }
        public void setSoTimeout(int ms) throws java.io.IOException {}
        public void setSendBufferSize(int n) throws java.io.IOException {}
        public void setReceiveBufferSize(int n) throws java.io.IOException {}
        public java.io.InputStream getInputStream() throws java.io.IOException {
            return new java.io.ByteArrayInputStream(new byte[0]);
        }
        public java.io.OutputStream getOutputStream() throws java.io.IOException {
            return new java.io.ByteArrayOutputStream();
        }
        public void close() throws java.io.IOException {
            ++closeCount;
            closedLatch.countDown();
        }
    """,
    "android.net.LocalServerSocket": """
        public static volatile LocalServerSocket lastCreated;
        public static final java.util.Map<java.io.FileDescriptor, LocalServerSocket> byFd =
                new java.util.concurrent.ConcurrentHashMap<>();
        public final java.io.FileDescriptor fd;
        public final java.util.concurrent.CountDownLatch inAccept =
                new java.util.concurrent.CountDownLatch(1);
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        private boolean woken;
        public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {
            this.fd = fd;
            byFd.put(fd, this);
            lastCreated = this;
        }
        public void wake() {
            synchronized (this) {
                woken = true;
                notifyAll();
            }
        }
        public LocalSocket accept() throws java.io.IOException {
            inAccept.countDown();
            synchronized (this) {
                while (!woken) {
                    try { wait(); }
                    catch (InterruptedException e) { throw new java.io.IOException("interrupted", e); }
                }
            }
            throw new java.io.IOException("shutdown");
        }
        public void close() throws java.io.IOException {
            ++closeCount;
            byFd.remove(fd, this);
            closedLatch.countDown();
        }
    """,
    "android.os.Build": """
        public static class VERSION { public static final int SDK_INT = 35; }
    """,
    "android.os.Process": "public static int myUid() { return 1000; }",
    "android.os.SystemClock": "public static long elapsedRealtime() { return 0L; } public static void sleep(long ms) {}",
    "android.system.OsConstants": """
        public static final int ENOENT = 2, SHUT_RDWR = 2, POLLIN = 1, EINTR = 4;
        public static boolean S_ISSOCK(int m) { return true; }
    """,
    "android.system.ErrnoException": """
        extends Exception
        public int errno = OsConstants.ENOENT;
    """,
    "android.system.StructPollfd": "public java.io.FileDescriptor fd; public short events, revents;",
    "android.system.StructStat": "public int st_mode, st_uid;",
    "android.system.Os": """
        public static StructStat lstat(String p) throws ErrnoException {
            if (!new java.io.File(p).exists()) throw new ErrnoException();
            StructStat st = new StructStat();
            st.st_mode = 1;
            st.st_uid = 1000;
            return st;
        }
        public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {
            android.net.LocalServerSocket srv = android.net.LocalServerSocket.byFd.get(fd);
            if (srv != null) srv.wake();
        }
        public static int poll(StructPollfd[] fds, int timeout) throws ErrnoException { return 0; }
    """,
    "android.util.Log": """
        public static int i(String t, String s) { return 0; }
        public static int w(String t, String s) { return 0; }
        public static int w(String t, String s, Throwable e) { return 0; }
    """,
    "dev.idroid.panel.DisplayLink": "static final boolean LOADED = false;",
    "dev.idroid.panel.AerialDecoder": """
        implements java.io.Closeable
        android.media.MediaCodec codec;
        boolean semiPlanar;
        static AerialDecoder open(java.io.File dir, int pid) { return null; }
        int configure(AvcProtocol s) { return 0; }
        boolean trySubmit(AvcProtocol s) { return false; }
        void readAhead(AvcProtocol s) {}
        public void close() {}
    """,
    "dev.idroid.panel.VideoFrames": """
        implements java.io.Closeable
        int width, height;
        boolean direct;
        VideoFrames(Object... args) {}
        void write(java.io.DataOutputStream out, int tag, Object... args) throws java.io.IOException {}
        public void close() {}
    """,
}

DRIVER = """package dev.idroid.panel;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

public class VideoDecoderLinkLifecycleTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    public static void main(String[] args) throws Exception {
        File sockFile = new File(args[0], "avc.sock");

        LocalSocket.bindTag = "old-boot";
        VideoDecoderLink oldLink = new VideoDecoderLink(sockFile, false);
        oldLink.start();
        LocalServerSocket oldSrv = LocalServerSocket.lastCreated;
        LocalSocket oldSock = LocalSocket.lastCreated;
        check(oldSrv.inAccept.await(2, TimeUnit.SECONDS), "oldLink entered accept()");

        LocalSocket.bindTag = "new-boot";
        VideoDecoderLink newLink = new VideoDecoderLink(sockFile, false);
        newLink.start();
        LocalServerSocket newSrv = LocalServerSocket.lastCreated;
        LocalSocket newSock = LocalSocket.lastCreated;
        check(newSrv.inAccept.await(2, TimeUnit.SECONDS), "newLink entered accept()");

        // Closing the previous boot's link must not delete the replacement boot's avc.sock.
        oldLink.close();
        check(oldSrv.closedLatch.await(2, TimeUnit.SECONDS), "oldSrv closed");
        check(oldSock.closedLatch.await(2, TimeUnit.SECONDS), "oldSock closed");
        check(sockFile.exists(), "replacement avc.sock survived oldLink.close()");
        String tag = new String(Files.readAllBytes(sockFile.toPath()), StandardCharsets.UTF_8);
        check("new-boot".equals(tag), "avc.sock still belongs to replacement link: " + tag);

        newLink.close();
        check(newSrv.closedLatch.await(2, TimeUnit.SECONDS), "newSrv closed");
        check(newSock.closedLatch.await(2, TimeUnit.SECONDS), "newSock closed");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    header = f"public class {cls}"
    if stripped.startswith("extends ") or stripped.startswith("implements "):
        first, *rest = stripped.split("\n", 1)
        header = f"{header} {first.strip()}"
        stripped = rest[0].strip() if rest else ""
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\n{header} {{\n{stripped}\n}}\n", encoding="utf-8")


class VideoDecoderLinkLifecycleTest(unittest.TestCase):
    def test_close_preserves_replacement_socket(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/VideoDecoderLinkLifecycleTest.java"
            driver.parent.mkdir(parents=True, exist_ok=True)
            driver.write_text(DRIVER, encoding="utf-8")
            java_files = [str(p) for p in src.rglob("*.java")]
            java_files.extend(str(PANEL / name) for name in PURE_SOURCES)
            comp = subprocess.run(
                ["javac", "--release", "8", "-encoding", "UTF-8", "-d", str(out), *java_files],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.VideoDecoderLinkLifecycleTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
