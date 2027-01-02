# SPDX-License-Identifier: GPL-3.0-or-later
"""Run VideoEncoderLink.serve against scripted MediaCodec candidates and an in-memory socket."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_video_decoder_link import PANEL, STUBS, write_stub


ENCODER = {
    "android.os.Build": STUBS["android.os.Build"],
    "android.util.Log": STUBS["android.util.Log"],
    "android.os.SystemClock": "public static long now; public static long elapsedRealtime() { return now; }",
    "android.os.Bundle": "public void putInt(String k, int v) {} public boolean isEmpty() { return true; }",
    "android.net.LocalSocket": """
        public java.io.ByteArrayOutputStream bytes = new java.io.ByteArrayOutputStream();
        public java.io.InputStream getInputStream() {
            java.nio.ByteBuffer data = java.nio.ByteBuffer.allocate(screen ? 16 : 8);
            data.putInt(2).putInt(2);
            if (screen) data.putInt(30).putInt(1000000);
            return new java.io.ByteArrayInputStream(data.array());
        }
        public boolean screen;
        public int failAt = -1;
        public java.io.OutputStream getOutputStream() {
            if (failAt < 0) return bytes;
            return new java.io.OutputStream() {
                public void write(int b) throws java.io.IOException {
                    if (bytes.size() == failAt) throw new java.io.IOException("partial write");
                    bytes.write(b);
                }
            };
        }
        public void setSoTimeout(int ms) {}
        public void shutdownInput() throws java.io.IOException {}
    """,
    "android.media.Image": """
        public static class Plane {
            public java.nio.ByteBuffer getBuffer() { return java.nio.ByteBuffer.allocate(4); }
            public int getRowStride() { return 2; }
            public int getPixelStride() { return 1; }
        }
        public Plane[] getPlanes() { return new Plane[]{new Plane(), new Plane(), new Plane()}; }
    """,
    "android.media.MediaFormat": """
        public static final String MIMETYPE_VIDEO_AVC = "avc", MIMETYPE_VIDEO_HEVC = "hevc",
                KEY_COLOR_FORMAT = "color", KEY_BITRATE_MODE = "", KEY_OPERATING_RATE = "", KEY_FRAME_RATE = "",
                KEY_BIT_RATE = "", KEY_I_FRAME_INTERVAL = "", KEY_MAX_B_FRAMES = "", KEY_LATENCY = "",
                KEY_PRIORITY = "", KEY_COLOR_STANDARD = "", KEY_COLOR_RANGE = "", KEY_COLOR_TRANSFER = "",
                KEY_STRIDE = "stride", KEY_SLICE_HEIGHT = "slice";
        public static final int COLOR_STANDARD_BT709 = 1, COLOR_STANDARD_BT601_NTSC = 2,
                COLOR_RANGE_LIMITED = 2, COLOR_TRANSFER_SDR_VIDEO = 3;
        String mime = MIMETYPE_VIDEO_AVC;
        int color, stride = 2;
        public static MediaFormat createVideoFormat(String m, int w, int h) {
            MediaFormat f = new MediaFormat();
            f.mime = m;
            return f;
        }
        public void setInteger(String k, int v) { if (k.equals(KEY_COLOR_FORMAT)) color = v; }
        public int getInteger(String k, int d) { return k.equals(KEY_STRIDE) ? stride : d; }
        public java.nio.ByteBuffer getByteBuffer(String k) {
            if (MIMETYPE_VIDEO_HEVC.equals(mime)) {
                if (!k.equals("csd-0")) return null;
                return java.nio.ByteBuffer.wrap(new byte[]{0,0,1,64,1, 0,0,1,66,1, 0,0,1,68,1});
            }
            return java.nio.ByteBuffer.wrap(new byte[]{0,0,1,(byte)(k.equals("csd-0") ? 103 : 104),1});
        }
    """,
    "android.media.MediaCodecInfo": """
        public static class VideoCapabilities {
            public android.util.Range<Integer> getBitrateRange() { return null; }
        }
        public static class EncoderCapabilities {
            public static final int BITRATE_MODE_CBR = 2;
            public boolean isBitrateModeSupported(int mode) { return false; }
        }
        public static class CodecCapabilities {
            public static final int COLOR_FormatYUV420Flexible = 0x7f420888, COLOR_FormatYUV420SemiPlanar = 21;
            public int[] colorFormats = {COLOR_FormatYUV420SemiPlanar, COLOR_FormatYUV420Flexible};
            public VideoCapabilities getVideoCapabilities() { return null; }
            public EncoderCapabilities getEncoderCapabilities() { return null; }
            public boolean isFormatSupported(MediaFormat f) { return true; }
        }
        final String name;
        MediaCodecInfo(String name) { this.name = name; }
        public boolean isEncoder() { return true; }
        public boolean isAlias() { return false; }
        public boolean isSoftwareOnly() { return false; }
        public boolean isHardwareAccelerated() { return true; }
        public String getName() { return name; }
        public String[] getSupportedTypes() { return new String[]{"avc","hevc"}; }
        public CodecCapabilities getCapabilitiesForType(String type) {
            CodecCapabilities c = new CodecCapabilities();
            if (name.equals("flexonly")) c.colorFormats = new int[]{CodecCapabilities.COLOR_FormatYUV420Flexible};
            else if (name.equals("none")) c.colorFormats = new int[0];
            return c;
        }
    """,
    "android.media.MediaCodecList": """
        public static final int REGULAR_CODECS = 0;
        public static String[] names;
        public MediaCodecList(int kind) {}
        public MediaCodecInfo[] getCodecInfos() {
            return java.util.Arrays.stream(names).map(MediaCodecInfo::new).toArray(MediaCodecInfo[]::new);
        }
    """,
    "android.media.MediaCodec": """
        public static final int BUFFER_FLAG_CODEC_CONFIG = 2, BUFFER_FLAG_KEY_FRAME = 1,
                INFO_TRY_AGAIN_LATER = -1, CONFIGURE_FLAG_ENCODE = 1;
        public static final String PARAMETER_KEY_REQUEST_SYNC_FRAME = "", PARAMETER_KEY_VIDEO_BITRATE = "";
        public static class BufferInfo { public int offset, size, flags; public long presentationTimeUs; }
        public static String attempts;
        public static int live;
        final String name;
        MediaFormat input;
        MediaCodec(String n) { name = n; }
        public static MediaCodec createByCodecName(String name) throws java.io.IOException {
            if (++live != 1) throw new AssertionError("previous codec leaked");
            return new MediaCodec(name);
        }
        public void configure(MediaFormat f, Object s, Object c, int flags) { input = f; }
        public void start() {
            attempts += name + (input.color == 21 ? "N" : "F");
            if (name.equals("layout") && input.color == 21) input.stride = 1;
        }
        public void release() { if (--live != 0) throw new AssertionError("double release"); }
        public String getName() { return name; }
        public MediaFormat getInputFormat() { return input; }
        public void setParameters(android.os.Bundle b) {}
        public int dequeueInputBuffer(long wait) {
            if (name.equals("stall")) android.os.SystemClock.now += 125;
            return 0;
        }
        public java.nio.ByteBuffer getInputBuffer(int i) {
            return java.nio.ByteBuffer.allocate(name.equals("short") ? 1 : 6);
        }
        public Image getInputImage(int i) { return new Image(); }
        public void queueInputBuffer(int i, int offset, int size, long pts, int flags) {}
        public int dequeueOutputBuffer(BufferInfo info, long wait) {
            if (name.equals("stall") || name.equals("format")) {
                android.os.SystemClock.now += wait / 1000;
                return name.equals("stall") ? INFO_TRY_AGAIN_LATER : -2;
            }
            info.size = 1;
            info.presentationTimeUs = name.equals("late") ? 1 : 0;
            return 0;
        }
        public MediaFormat getOutputFormat() {
            if (name.equals("missing")) {
                return new MediaFormat() {
                    public java.nio.ByteBuffer getByteBuffer(String k) { return null; }
                };
            }
            MediaFormat out = new MediaFormat();
            out.mime = input != null ? input.mime : MediaFormat.MIMETYPE_VIDEO_AVC;
            return out;
        }
        public java.nio.ByteBuffer getOutputBuffer(int i) { return java.nio.ByteBuffer.allocate(1); }
        public void releaseOutputBuffer(int i, boolean render) {}
    """,
}


DRIVER = """package dev.idroid.panel;
import android.media.MediaCodec;
import android.media.MediaCodecList;
import android.net.LocalSocket;
import android.os.SystemClock;
import java.util.Arrays;

public class Probe {
    static void check(boolean ok, String detail) {
        if (!ok) throw new AssertionError(detail + " attempts=" + MediaCodec.attempts);
    }

    static void serve(int mode, String expected, int bytes, String... names) throws Exception {
        LocalSocket socket = new LocalSocket();
        socket.screen = mode == 9;
        boolean partial = bytes == 1 || (mode == 9 && bytes == 5);
        socket.failAt = partial ? bytes : -1;
        SystemClock.now = 0;
        MediaCodecList.names = names;
        MediaCodec.attempts = "";
        try {
            VideoEncoderLink.serve(socket, mode);
            check(!partial, "expected I/O failure");
        } catch (java.io.IOException e) {
            if (!partial) throw e;
        } finally {
            check(MediaCodec.live == 0, "unreleased codec");
        }
        check(expected.equals(MediaCodec.attempts), "wrong codec order");
        check(bytes == socket.bytes.size(), "unexpected handshake length: " + socket.bytes.size());
        if (mode != 9 && bytes == 12) check(Arrays.equals(socket.bytes.toByteArray(), new byte[]{0,0,0,2,0,0,0,2,103,1,104,1}),
                "expected exactly one pair of parameter sets");
        if (mode == 9 && bytes == 22) check(Arrays.equals(socket.bytes.toByteArray(),
                new byte[]{0,0,0,1, 0,0,0,2, 0,0,0,2, 0,0,0,2, 64,1, 66,1, 68,1}),
                "expected HEVC readiness word and VPS/SPS/PPS");
    }

    public static void main(String[] args) throws Exception {
        // Mode 8: Camera AVC
        serve(8, "layoutNlayoutF", 12, "layout");
        serve(8, "flexonlyF", 12, "flexonly");
        serve(8, "layoutNlateNmissingNokN", 12, "layout", "late", "missing", "ok");
        serve(8, "missingNmissingF", 0, "missing");
        serve(8, "shortNokN", 12, "short", "ok");
        serve(8, "stallNokN", 12, "stall", "ok");
        serve(8, "okN", 1, "ok", "other");
        serve(8, "stallNstallNstallN", 0, "stall", "stall", "stall", "ok");
        check(SystemClock.now == 1500, "dequeues exceeded the probe deadline");
        serve(8, "formatN", 0, "format", "ok");
        check(SystemClock.now == 1500, "repeated format changes extended the deadline");
        serve(8, "", 0, "none");

        // Mode 11: CarPlay / AirPlay H.264
        serve(11, "flexonlyF", 12, "flexonly");
        serve(11, "layoutNlayoutF", 12, "layout");
        serve(11, "layoutNlateNmissingNokN", 12, "layout", "late", "missing", "ok");
        serve(11, "okN", 1, "ok", "other");
        serve(11, "stallNstallNstallN", 0, "stall", "stall", "stall", "ok");
        check(SystemClock.now == 1500, "mode 11 dequeues exceeded the probe deadline");
        serve(11, "", 0, "none");

        // Mode 9: AirPlay HEVC
        serve(9, "flexonlyF", 22, "flexonly");
        serve(9, "layoutNlayoutF", 22, "layout");
        serve(9, "layoutNlateNmissingNokN", 22, "layout", "late", "missing", "ok");
        serve(9, "okN", 5, "ok", "other"); // 4-byte readiness word + 1 byte before write failure
        serve(9, "stallNstallNstallN", 4, "stall", "stall", "stall", "ok");
        check(SystemClock.now == 1500, "mode 9 dequeues exceeded the probe deadline");
        serve(9, "", 0, "none");
    }
}
"""


class VideoEncoderLinkTest(unittest.TestCase):
    def test_camera_admission(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, body in ENCODER.items():
                write_stub(root, name, body)
            (root / "Range.java").write_text("package android.util; public class Range<T> {"
                                             "public T getLower(){return null;} public T getUpper(){return null;}}")
            (root / "Probe.java").write_text(DRIVER, encoding="utf-8")
            sources = [PANEL / name for name in ("AvcProtocol.java", "LocalSocketInput.java", "VideoEncoderLink.java")]
            subprocess.run(["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp,
                            *root.rglob("*.java"), *sources], check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.Probe"], check=True, timeout=15)

    def test_output_bounds_before_alloc(self):
        driver = """package dev.idroid.panel;
import android.media.MediaCodec;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Arrays;

public class OutputBoundsProbe {
    static void expectFail(ByteBuffer buf, int off, int size, byte[] dst, String label) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        info.offset = off;
        info.size = size;
        try {
            VideoEncoderLink.copyOutput(buf, info, dst);
            throw new AssertionError("expected IOException for " + label);
        } catch (IOException expected) {}
    }

    public static void main(String[] args) throws Exception {
        // Android MediaCodec.getOutputBuffer(int) returns a buffer already positioned and limited
        // to [offset, offset + size]. Relative get() must read that slice without altering bounds.
        ByteBuffer raw = ByteBuffer.wrap(new byte[]{9, 8, 7, 0, 0, 0, 1, 0x65, 0x42, 7, 6});
        raw.position(3);
        raw.limit(9);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        info.offset = 3;
        info.size = 6;
        byte[] dst = VideoEncoderLink.copyOutput(raw, info, new byte[2]);
        byte[] got = Arrays.copyOf(dst, info.size);
        byte[] want = new byte[]{0, 0, 0, 1, 0x65, 0x42};
        if (!Arrays.equals(got, want)) throw new AssertionError("wrong slice: " + Arrays.toString(got));

        byte[] small = new byte[2];
        expectFail(null, 0, 1, small, "null buffer");
        raw.position(3);
        raw.limit(9);
        expectFail(raw, 3, 0, small, "zero size");
        expectFail(raw, 3, -4, small, "negative size");
        raw.position(3);
        raw.limit(8);
        expectFail(raw, 3, 6, small, "truncated remaining bytes");
        raw.position(3);
        raw.limit(9);
        expectFail(raw, 3, Integer.MAX_VALUE, small, "oversized info.size before alloc");
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, body in ENCODER.items():
                write_stub(root, name, body)
            (root / "Range.java").write_text("package android.util; public class Range<T> {"
                                             "public T getLower(){return null;} public T getUpper(){return null;}}")
            (root / "OutputBoundsProbe.java").write_text(driver, encoding="utf-8")
            sources = [PANEL / name for name in ("AvcProtocol.java", "LocalSocketInput.java", "VideoEncoderLink.java")]
            subprocess.run(["javac", "--release", "8", "-encoding", "UTF-8", "-d", tmp,
                            *root.rglob("*.java"), *sources], check=True, timeout=30)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.OutputBoundsProbe"], check=True, timeout=15)


if __name__ == "__main__":
    unittest.main()
