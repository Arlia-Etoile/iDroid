# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify CameraLink listener shutdown, socket-path ownership, and startup cleanup."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

PURE_SOURCES = [
    "CameraFlash.java",
    "CameraLensGeometry.java",
    "CameraLink.java",
    "CameraMetering.java",
    "CameraSelection.java",
    "CameraYuv.java",
    "LocalSocketInput.java",
]

STUBS = {
    "android.Manifest": """
        public static class permission {
            public static final String CAMERA = "android.permission.CAMERA";
        }
    """,
    "android.content.pm.PackageManager": "public static final int PERMISSION_GRANTED = 0;",
    "android.content.Context": """
        public static final int MODE_PRIVATE = 0;
        public android.hardware.camera2.CameraManager cameraManager =
                new android.hardware.camera2.CameraManager();
        public int checkSelfPermission(String p) { return -1; }
        public Context getApplicationContext() { return this; }
        public <T> T getSystemService(Class<T> type) {
            if (type == android.hardware.camera2.CameraManager.class) return type.cast(cameraManager);
            return null;
        }
        public android.content.SharedPreferences getSharedPreferences(String n, int m) {
            return new android.content.SharedPreferences();
        }
        public android.content.res.Resources getResources() {
            return new android.content.res.Resources();
        }
        public java.io.File getFilesDir() { return new java.io.File("."); }
    """,
    "android.content.res.Resources": """
        public android.util.DisplayMetrics getDisplayMetrics() {
            return new android.util.DisplayMetrics();
        }
    """,
    "android.widget.Toast": """
        public static final int LENGTH_LONG = 1;
        public static Toast makeText(android.content.Context c, int id, int d) { return new Toast(); }
        public void show() {}
    """,
    "dev.idroid.panel.R": """
        public static class string {
            public static final int camera_permission_off = 1;
        }
    """,
    "android.content.SharedPreferences": """
        public boolean getBoolean(String k, boolean d) { return d; }
        public Editor edit() { return new Editor(); }
        public static class Editor {
            public Editor putBoolean(String k, boolean v) { return this; }
            public void apply() {}
        }
    """,
    "android.app.Activity": """
        extends android.content.Context
        public void runOnUiThread(Runnable r) { r.run(); }
        public void requestPermissions(String[] p, int code) {}
        public android.view.WindowManager getWindowManager() { return null; }
    """,
    "android.app.ActivityManager": """
        public static class MemoryInfo { public long totalMem; public long availMem; }
        public void getMemoryInfo(MemoryInfo out) {}
    """,
    "android.view.WindowManager": "public android.view.Display getDefaultDisplay() { return null; }",
    "android.view.Display": """
        public static final int DEFAULT_DISPLAY = 0;
        public static class Mode {
            public int getPhysicalWidth() { return 0; }
            public int getPhysicalHeight() { return 0; }
        }
        public Mode getMode() { return new Mode(); }
        public int getRotation() { return 0; }
        public void getRealMetrics(android.util.DisplayMetrics m) {}
    """,
    "android.view.Surface": """
        public static final int ROTATION_0 = 0, ROTATION_90 = 1, ROTATION_180 = 2, ROTATION_270 = 3;
    """,
    "android.hardware.display.DisplayManager": """
        public android.view.Display getDisplay(int id) { return null; }
    """,
    "android.util.DisplayMetrics": "public int widthPixels, heightPixels;",
    "android.util.Log": """
        public static int v(String t, String s) { return 0; }
        public static int d(String t, String s) { return 0; }
        public static int i(String t, String s) { return 0; }
        public static int w(String t, String s) { return 0; }
        public static int w(String t, String s, Throwable e) { return 0; }
        public static int e(String t, String s) { return 0; }
        public static int e(String t, String s, Throwable e) { return 0; }
    """,
    "android.util.Range": """
        <T extends Comparable<? super T>>
        private final T lo, hi;
        public Range(T lo, T hi) { this.lo = lo; this.hi = hi; }
        public T getLower() { return lo; }
        public T getUpper() { return hi; }
        public boolean contains(T value) { return lo.compareTo(value) <= 0 && value.compareTo(hi) <= 0; }
        public T clamp(T value) {
            if (value.compareTo(lo) < 0) return lo;
            if (value.compareTo(hi) > 0) return hi;
            return value;
        }
    """,
    "android.util.Rational": """
        private final int num, den;
        public Rational(int num, int den) { this.num = num; this.den = den; }
        public float floatValue() { return den == 0 ? 0f : (float) num / den; }
        public double doubleValue() { return den == 0 ? 0d : (double) num / den; }
    """,
    "android.util.Size": """
        private final int w, h;
        public Size(int w, int h) { this.w = w; this.h = h; }
        public int getWidth() { return w; }
        public int getHeight() { return h; }
    """,
    "android.util.SizeF": """
        private final float w, h;
        public SizeF(float w, float h) { this.w = w; this.h = h; }
        public float getWidth() { return w; }
        public float getHeight() { return h; }
    """,
    "android.graphics.ImageFormat": "public static final int YUV_420_888 = 35, JPEG = 256;",
    "android.graphics.Rect": """
        public int left, top, right, bottom;
        public Rect() {}
        public Rect(int l, int t, int r, int b) { left = l; top = t; right = r; bottom = b; }
        public boolean isEmpty() { return left >= right || top >= bottom; }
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
        public long getTimestamp() { return 0; }
        public Plane[] getPlanes() { return new Plane[0]; }
        public void close() {}
    """,
    "android.media.ImageReader": """
        public interface OnImageAvailableListener { void onImageAvailable(ImageReader reader); }
        public static ImageReader newInstance(int w, int h, int fmt, int max) { return new ImageReader(); }
        public int getWidth() { return 0; }
        public int getHeight() { return 0; }
        public android.view.Surface getSurface() { return new android.view.Surface(); }
        public void setOnImageAvailableListener(OnImageAvailableListener l, android.os.Handler h) {}
        public Image acquireLatestImage() { return null; }
        public Image acquireNextImage() { return null; }
        public void close() {}
    """,
    "android.os.Build": """
        public static class VERSION { public static final int SDK_INT = 35; }
        public static class VERSION_CODES {
            public static final int P = 28, Q = 29, R = 30, S = 31;
        }
    """,
    "android.os.Looper": "public static Looper getMainLooper() { return new Looper(); }",
    "android.os.Handler": """
        public Handler(Looper looper) {}
        public boolean post(Runnable r) { r.run(); return true; }
        public boolean postDelayed(Runnable r, long delay) { return true; }
        public void removeCallbacks(Runnable r) {}
    """,
    "android.os.HandlerThread": """
        extends Thread
        public static final java.util.concurrent.atomic.AtomicInteger startedCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static final java.util.concurrent.atomic.AtomicInteger quitCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static volatile String failStartName;
        private boolean quitting;
        private boolean started;
        public HandlerThread(String name) { super(name); }
        @Override public synchronized void start() {
            if (getName().equals(failStartName)) throw new RuntimeException("handler thread failed: " + getName());
            started = true;
            startedCount.incrementAndGet();
            super.start();
        }
        @Override public void run() {
            synchronized (this) {
                while (!quitting) {
                    try { wait(); }
                    catch (InterruptedException e) { break; }
                }
            }
        }
        public Looper getLooper() { return new Looper(); }
        public synchronized boolean quitSafely() {
            if (!started || quitting) return false;
            quitting = true;
            quitCount.incrementAndGet();
            notifyAll();
            return true;
        }
    """,
    "android.os.Process": "public static int myUid() { return 1000; }",
    "android.net.Credentials": """
        public int getUid() { return 1000; }
        public int getPid() { return 42; }
    """,
    "android.net.LocalSocketAddress": """
        public enum Namespace { FILESYSTEM, ABSTRACT }
        public final String name;
        public LocalSocketAddress(String name, Namespace ns) { this.name = name; }
    """,
    "android.net.LocalSocket": """
        implements java.io.Closeable
        public static final int SOCKET_STREAM = 2;
        public static volatile java.io.IOException failBind;
        public static volatile LocalSocket lastCreated;
        public static volatile String bindTag = "sock";
        public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int closeCount;
        public volatile boolean closedOutsideAcceptThread;
        public volatile boolean shutdownCalled;
        public volatile boolean shutdownAfterClose;
        public volatile Thread ownerAcceptThread;
        public LocalSocket() {
            lastCreated = this;
            android.system.Os.track(this);
        }
        public LocalSocket(int type) {
            lastCreated = this;
            android.system.Os.track(this);
        }
        public void bind(LocalSocketAddress addr) throws java.io.IOException {
            if (failBind != null) throw failBind;
            java.io.File f = new java.io.File(addr.name);
            try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
                out.write(bindTag.getBytes(java.nio.charset.StandardCharsets.UTF_8));
            }
        }
        public java.io.FileDescriptor getFileDescriptor() { return fd; }
        public Credentials getPeerCredentials() throws java.io.IOException { return new Credentials(); }
        public void setSoTimeout(int ms) throws java.io.IOException {}
        public java.io.InputStream getInputStream() throws java.io.IOException {
            return new java.io.ByteArrayInputStream(new byte[0]);
        }
        public java.io.OutputStream getOutputStream() throws java.io.IOException {
            return new java.io.ByteArrayOutputStream();
        }
        public void shutdownInput() throws java.io.IOException {}
        public void shutdownOutput() throws java.io.IOException {}
        public void close() throws java.io.IOException {
            if (ownerAcceptThread != null && Thread.currentThread() != ownerAcceptThread) {
                closedOutsideAcceptThread = true;
            }
            ++closeCount;
            closedLatch.countDown();
        }
    """,
    "android.net.LocalServerSocket": """
        public static volatile java.io.IOException failConstruct;
        public static volatile java.io.IOException spontaneousAcceptError;
        public static volatile int transientAcceptErrors;
        public static volatile LocalSocket queuedPeer;
        public static final java.util.Map<java.io.FileDescriptor, LocalServerSocket> byFd =
                new java.util.concurrent.ConcurrentHashMap<>();
        public static volatile LocalServerSocket lastCreated;
        public final java.io.FileDescriptor fd;
        public final java.util.concurrent.CountDownLatch inAccept =
                new java.util.concurrent.CountDownLatch(1);
        public final java.util.concurrent.CountDownLatch closedLatch =
                new java.util.concurrent.CountDownLatch(1);
        public volatile int acceptCalls;
        public volatile int closeCount;
        public volatile boolean closedOutsideAcceptThread;
        public volatile Thread acceptThread;
        private boolean woken;
        public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {
            if (failConstruct != null) throw failConstruct;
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
            ++acceptCalls;
            acceptThread = Thread.currentThread();
            LocalSocket sock = android.system.Os.socketFor(fd);
            if (sock != null) sock.ownerAcceptThread = acceptThread;
            inAccept.countDown();
            if (transientAcceptErrors > 0) {
                --transientAcceptErrors;
                throw new java.io.IOException("transient EMFILE");
            }
            LocalSocket nextPeer = queuedPeer;
            if (nextPeer != null) {
                queuedPeer = null;
                return nextPeer;
            }
            if (spontaneousAcceptError != null) throw spontaneousAcceptError;
            synchronized (this) {
                while (!woken) {
                    try { wait(); }
                    catch (InterruptedException e) { throw new java.io.IOException("interrupted", e); }
                }
            }
            throw new java.io.IOException("shutdown");
        }
        public void close() throws java.io.IOException {
            if (acceptThread != null && Thread.currentThread() != acceptThread) {
                closedOutsideAcceptThread = true;
            }
            ++closeCount;
            byFd.remove(fd, this);
            closedLatch.countDown();
        }
    """,
    "android.system.OsConstants": "public static final int SHUT_RDWR = 2;",
    "android.system.ErrnoException": "extends Exception",
    "android.system.Os": """
        public static final java.util.Map<java.io.FileDescriptor, android.net.LocalSocket> sockets =
                new java.util.concurrent.ConcurrentHashMap<>();
        public static final java.util.concurrent.atomic.AtomicInteger shutdownCount =
                new java.util.concurrent.atomic.AtomicInteger();
        public static volatile boolean shutdownOnClosedFd;
        public static android.net.LocalSocket socketFor(java.io.FileDescriptor fd) {
            return sockets.get(fd);
        }
        public static void track(android.net.LocalSocket s) { sockets.put(s.fd, s); }
        public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {
            if (how != OsConstants.SHUT_RDWR) throw new AssertionError("unexpected how=" + how);
            shutdownCount.incrementAndGet();
            android.net.LocalSocket s = sockets.get(fd);
            if (s != null) {
                s.shutdownCalled = true;
                if (s.closeCount > 0) {
                    s.shutdownAfterClose = true;
                    shutdownOnClosedFd = true;
                }
            }
            android.net.LocalServerSocket srv = android.net.LocalServerSocket.byFd.get(fd);
            if (srv != null) srv.wake();
        }
    """,
    "android.hardware.camera2.CameraAccessException": "extends Exception",
    "android.hardware.camera2.CameraCharacteristics": """
        public static final class Key<T> {}
        public static final int LENS_FACING_FRONT = 0, LENS_FACING_BACK = 1;
        public static final int REQUEST_AVAILABLE_CAPABILITIES_BURST_CAPTURE = 6;
        public static final Key<Integer> LENS_FACING = new Key<>();
        public static final Key<Integer> SENSOR_ORIENTATION = new Key<>();
        public static final Key<Boolean> FLASH_INFO_AVAILABLE = new Key<>();
        public static final Key<Float> LENS_INFO_MINIMUM_FOCUS_DISTANCE = new Key<>();
        public static final Key<float[]> LENS_INFO_AVAILABLE_APERTURES = new Key<>();
        public static final Key<float[]> LENS_INFO_AVAILABLE_FOCAL_LENGTHS = new Key<>();
        public static final Key<int[]> LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION = new Key<>();
        public static final Key<int[]> CONTROL_AE_AVAILABLE_MODES = new Key<>();
        public static final Key<int[]> CONTROL_AF_AVAILABLE_MODES = new Key<>();
        public static final Key<int[]> CONTROL_AWB_AVAILABLE_MODES = new Key<>();
        public static final Key<int[]> EDGE_AVAILABLE_EDGE_MODES = new Key<>();
        public static final Key<int[]> NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES = new Key<>();
        public static final Key<int[]> REQUEST_AVAILABLE_CAPABILITIES = new Key<>();
        public static final Key<int[]> SCALER_AVAILABLE_ROTATE_AND_CROP_MODES = new Key<>();
        public static final Key<Integer> CONTROL_MAX_REGIONS_AE = new Key<>();
        public static final Key<Integer> CONTROL_MAX_REGIONS_AF = new Key<>();
        public static final Key<android.util.Range<Integer>> CONTROL_AE_COMPENSATION_RANGE = new Key<>();
        public static final Key<android.util.Rational> CONTROL_AE_COMPENSATION_STEP = new Key<>();
        public static final Key<android.util.Range<Integer>[]> CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES = new Key<>();
        public static final Key<android.util.Range<Float>> CONTROL_ZOOM_RATIO_RANGE = new Key<>();
        public static final Key<android.graphics.Rect> SENSOR_INFO_ACTIVE_ARRAY_SIZE = new Key<>();
        public static final Key<android.util.SizeF> SENSOR_INFO_PHYSICAL_SIZE = new Key<>();
        public static final Key<android.hardware.camera2.params.StreamConfigurationMap>
                SCALER_STREAM_CONFIGURATION_MAP = new Key<>();
        public <T> T get(Key<T> key) { return null; }
        public java.util.Set<String> getPhysicalCameraIds() { return java.util.Collections.emptySet(); }
    """,
    "android.hardware.camera2.params.StreamConfigurationMap": """
        public android.util.Size[] getOutputSizes(int format) { return null; }
        public long getOutputMinFrameDuration(int format, android.util.Size size) { return 0L; }
    """,
    "android.hardware.camera2.params.MeteringRectangle": """
        public static final int METERING_WEIGHT_MAX = 1000;
        public MeteringRectangle(int x, int y, int w, int h, int weight) {}
    """,
    "android.hardware.camera2.CaptureRequest": """
        public static final class Key<T> {}
        public static final int CONTROL_AE_MODE_ON = 1, CONTROL_AE_MODE_ON_AUTO_FLASH = 2,
                CONTROL_AE_MODE_ON_ALWAYS_FLASH = 3;
        public static final int CONTROL_AE_PRECAPTURE_TRIGGER_IDLE = 0,
                CONTROL_AE_PRECAPTURE_TRIGGER_START = 1;
        public static final int CONTROL_AF_MODE_AUTO = 1, CONTROL_AF_MODE_CONTINUOUS_VIDEO = 3,
                CONTROL_AF_MODE_CONTINUOUS_PICTURE = 4;
        public static final int CONTROL_AF_TRIGGER_START = 1, CONTROL_AF_TRIGGER_CANCEL = 2;
        public static final int CONTROL_AWB_MODE_AUTO = 1;
        public static final int EDGE_MODE_HIGH_QUALITY = 2;
        public static final int NOISE_REDUCTION_MODE_HIGH_QUALITY = 2;
        public static final int LENS_OPTICAL_STABILIZATION_MODE_ON = 1;
        public static final int SCALER_ROTATE_AND_CROP_NONE = 0, SCALER_ROTATE_AND_CROP_90 = 1,
                SCALER_ROTATE_AND_CROP_180 = 2, SCALER_ROTATE_AND_CROP_270 = 3;
        public static final Key<Integer> CONTROL_AE_MODE = new Key<>();
        public static final Key<Integer> CONTROL_AE_EXPOSURE_COMPENSATION = new Key<>();
        public static final Key<Integer> CONTROL_AE_PRECAPTURE_TRIGGER = new Key<>();
        public static final Key<android.hardware.camera2.params.MeteringRectangle[]> CONTROL_AE_REGIONS = new Key<>();
        public static final Key<android.util.Range<Integer>> CONTROL_AE_TARGET_FPS_RANGE = new Key<>();
        public static final Key<Integer> CONTROL_AF_MODE = new Key<>();
        public static final Key<android.hardware.camera2.params.MeteringRectangle[]> CONTROL_AF_REGIONS = new Key<>();
        public static final Key<Integer> CONTROL_AF_TRIGGER = new Key<>();
        public static final Key<Integer> CONTROL_AWB_MODE = new Key<>();
        public static final Key<Float> CONTROL_ZOOM_RATIO = new Key<>();
        public static final Key<Integer> EDGE_MODE = new Key<>();
        public static final Key<Integer> FLASH_MODE = new Key<>();
        public static final Key<Integer> JPEG_ORIENTATION = new Key<>();
        public static final Key<Byte> JPEG_QUALITY = new Key<>();
        public static final Key<Integer> LENS_OPTICAL_STABILIZATION_MODE = new Key<>();
        public static final Key<Integer> NOISE_REDUCTION_MODE = new Key<>();
        public static final Key<Integer> SCALER_ROTATE_AND_CROP = new Key<>();
        public static class Builder {
            public void addTarget(android.view.Surface s) {}
            public <T> void set(Key<T> k, T v) {}
            public CaptureRequest build() { return new CaptureRequest(); }
        }
    """,
    "android.hardware.camera2.CaptureResult": """
        public static final class Key<T> {}
        public static final int CONTROL_AE_STATE_INACTIVE = 0, CONTROL_AE_STATE_CONVERGED = 2,
                CONTROL_AE_STATE_LOCKED = 3, CONTROL_AE_STATE_FLASH_REQUIRED = 4;
        public static final int CONTROL_AF_STATE_INACTIVE = 0, CONTROL_AF_STATE_PASSIVE_SCAN = 1,
                CONTROL_AF_STATE_ACTIVE_SCAN = 3;
        public static final Key<Integer> CONTROL_AE_STATE = new Key<>();
        public static final Key<Integer> CONTROL_AF_STATE = new Key<>();
        public static final Key<Float> LENS_APERTURE = new Key<>();
        public static final Key<String> LOGICAL_MULTI_CAMERA_ACTIVE_PHYSICAL_ID = new Key<>();
        public static final Key<Long> SENSOR_EXPOSURE_TIME = new Key<>();
        public static final Key<Integer> SENSOR_SENSITIVITY = new Key<>();
        public <T> T get(Key<T> key) { return null; }
        public long getFrameNumber() { return 0; }
    """,
    "android.hardware.camera2.TotalCaptureResult": "extends CaptureResult",
    "android.hardware.camera2.CaptureFailure": "",
    "android.hardware.camera2.CameraDevice": """
        public static final int TEMPLATE_PREVIEW = 1, TEMPLATE_STILL_CAPTURE = 2;
        public static abstract class StateCallback {
            public static final int ERROR_CAMERA_DEVICE = 4, ERROR_CAMERA_SERVICE = 5;
            public abstract void onOpened(CameraDevice camera);
            public abstract void onDisconnected(CameraDevice camera);
            public abstract void onError(CameraDevice camera, int error);
        }
        public String getId() { return "0"; }
        public CaptureRequest.Builder createCaptureRequest(int template) throws CameraAccessException {
            return new CaptureRequest.Builder();
        }
        public void createCaptureSession(java.util.List<android.view.Surface> outputs,
                CameraCaptureSession.StateCallback cb, android.os.Handler h) throws CameraAccessException {}
        public void close() {}
    """,
    "android.hardware.camera2.CameraCaptureSession": """
        public static abstract class CaptureCallback {
            public void onCaptureStarted(CameraCaptureSession s, CaptureRequest r, long ts, long frame) {}
            public void onCaptureCompleted(CameraCaptureSession s, CaptureRequest r, TotalCaptureResult res) {}
            public void onCaptureFailed(CameraCaptureSession s, CaptureRequest r, CaptureFailure f) {}
        }
        public static abstract class StateCallback {
            public abstract void onConfigured(CameraCaptureSession session);
            public abstract void onConfigureFailed(CameraCaptureSession session);
        }
        public int setRepeatingRequest(CaptureRequest r, CaptureCallback cb, android.os.Handler h)
                throws CameraAccessException { return 0; }
        public int capture(CaptureRequest r, CaptureCallback cb, android.os.Handler h)
                throws CameraAccessException { return 0; }
        public void close() {}
    """,
    "android.hardware.camera2.CameraManager": """
        public static abstract class AvailabilityCallback {
            public void onCameraAvailable(String id) {}
            public void onCameraAccessPrioritiesChanged() {}
        }
        public int registerCount;
        public int unregisterCount;
        public void registerAvailabilityCallback(AvailabilityCallback cb, android.os.Handler h) {
            ++registerCount;
        }
        public void unregisterAvailabilityCallback(AvailabilityCallback cb) {
            ++unregisterCount;
        }
        public String[] getCameraIdList() throws CameraAccessException { return new String[0]; }
        public CameraCharacteristics getCameraCharacteristics(String id) throws CameraAccessException {
            return new CameraCharacteristics();
        }
        public void openCamera(String id, CameraDevice.StateCallback cb, android.os.Handler h)
                throws CameraAccessException {}
    """,
    "org.json.JSONException": "extends Exception",
    "org.json.JSONObject": """
        public JSONObject put(String k, Object v) throws JSONException { return this; }
        public JSONObject put(String k, int v) throws JSONException { return this; }
        public JSONObject put(String k, double v) throws JSONException { return this; }
        public JSONObject put(String k, boolean v) throws JSONException { return this; }
    """,
    "dev.idroid.panel.Device": """
        static final Device PHONE = new Device();
        static Device current(android.content.Context c) { return PHONE; }
    """,
    "dev.idroid.panel.Kernel": """
        static java.io.File homeDir;
        static java.io.File home(android.content.Context c) { return homeDir; }
    """,
    "dev.idroid.panel.TorchLink": """
        interface CameraTorch { void set(boolean on); }
        static void cameraOpening(String id, boolean hasFlash, CameraTorch t) {}
        static boolean cameraConfigured(String id, boolean hasFlash, CameraTorch t) { return false; }
        static void cameraTorchSet(CameraTorch t, boolean on) {}
        static void cameraClosed(CameraTorch t) {}
        static boolean isCurrentCameraRequest(CameraTorch t, boolean on) { return false; }
    """,
    "dev.idroid.panel.VideoEncoderLink": """
        static final int MODE_CAMERA_AVC = 8, MODE_SCREEN_HEVC = 9, MODE_CARPLAY_AVC = 11;
        static void serve(android.net.LocalSocket s, int mode, int fps) {}
    """,
    "dev.idroid.panel.CameraJpeg": """
        static byte[] decodeToNv12Frame(byte[] jpeg, int w, int h, int rot, long ts) { return null; }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.app.Activity;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.HandlerThread;
import android.system.Os;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

public class CameraLinkLifecycleTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError("FAIL: " + msg);
    }

    private static void resetStubs() {
        LocalSocket.failBind = null;
        LocalSocket.lastCreated = null;
        LocalServerSocket.failConstruct = null;
        LocalServerSocket.spontaneousAcceptError = null;
        LocalServerSocket.transientAcceptErrors = 0;
        LocalServerSocket.queuedPeer = null;
        LocalServerSocket.lastCreated = null;
        LocalServerSocket.byFd.clear();
        Os.sockets.clear();
        Os.shutdownCount.set(0);
        Os.shutdownOnClosedFd = false;
        HandlerThread.startedCount.set(0);
        HandlerThread.quitCount.set(0);
        HandlerThread.failStartName = null;
    }

    public static void main(String[] args) throws Exception {
        File home = new File(args[0]);
        Kernel.homeDir = home;
        File sockFile = new File(home, "camera.sock");

        // 1. close() wakes blocked accept() via SHUT_RDWR, closes listener/bound only on
        //    camera-link thread, does not unlink camera.sock, and is idempotent.
        resetStubs();
        Activity a1 = new Activity();
        LocalSocket.bindTag = "first";
        CameraLink link1 = new CameraLink(a1);
        LocalSocket sock1 = LocalSocket.lastCreated;
        LocalServerSocket srv1 = LocalServerSocket.lastCreated;
        check(srv1.inAccept.await(2, TimeUnit.SECONDS), "link1 entered accept()");
        check(sockFile.exists(), "camera.sock exists after bind");

        link1.close();
        check(srv1.closedLatch.await(2, TimeUnit.SECONDS), "srv1 closed on camera-link thread");
        check(sock1.closedLatch.await(2, TimeUnit.SECONDS), "sock1 closed on camera-link thread");
        srv1.acceptThread.join(2000);
        check(!srv1.acceptThread.isAlive(), "camera-link thread exited after close()");
        check(Os.shutdownCount.get() == 1 && sock1.shutdownCalled, "close() called Os.shutdown(SHUT_RDWR) once");
        check(!sock1.shutdownAfterClose && !Os.shutdownOnClosedFd, "shutdown happened before close");
        check(srv1.closeCount == 1 && sock1.closeCount == 1, "listener and bound each closed once");
        check(!srv1.closedOutsideAcceptThread && !sock1.closedOutsideAcceptThread,
                "listener and bound closed only on accept thread");
        check(sockFile.exists(), "close() must not unlink camera.sock");
        check(a1.cameraManager.registerCount == 1 && a1.cameraManager.unregisterCount == 1,
                "availability callback registered and unregistered once");

        // Second close() is a no-op.
        link1.close();
        check(Os.shutdownCount.get() == 1, "second close() did not call Os.shutdown again");
        check(a1.cameraManager.unregisterCount == 1, "second close() did not double-unregister");

        // 2. Activity recreation overlap: replacement link binds camera.sock before old.close().
        resetStubs();
        Activity oldAct = new Activity();
        Activity newAct = new Activity();
        LocalSocket.bindTag = "old-activity";
        CameraLink oldLink = new CameraLink(oldAct);
        LocalSocket oldSock = LocalSocket.lastCreated;
        LocalServerSocket oldSrv = LocalServerSocket.lastCreated;
        check(oldSrv.inAccept.await(2, TimeUnit.SECONDS), "oldLink entered accept()");

        LocalSocket.bindTag = "new-activity";
        CameraLink newLink = new CameraLink(newAct);
        LocalSocket newSock = LocalSocket.lastCreated;
        LocalServerSocket newSrv = LocalServerSocket.lastCreated;
        check(newSrv.inAccept.await(2, TimeUnit.SECONDS), "newLink entered accept()");

        oldLink.close();
        check(oldSrv.closedLatch.await(2, TimeUnit.SECONDS), "oldSrv closed");
        check(oldSock.closedLatch.await(2, TimeUnit.SECONDS), "oldSock closed");
        check(sockFile.exists(), "replacement camera.sock survived oldLink.close()");
        String content = new String(Files.readAllBytes(sockFile.toPath()), StandardCharsets.UTF_8);
        check("new-activity".equals(content), "camera.sock still belongs to replacement link: " + content);
        check(newSrv.acceptThread.isAlive() && newSock.closeCount == 0, "newLink remains active");

        newLink.close();
        check(newSrv.closedLatch.await(2, TimeUnit.SECONDS), "newSrv closed");
        check(newSock.closedLatch.await(2, TimeUnit.SECONDS), "newSock closed");
        newSrv.acceptThread.join(2000);
        check(!newSrv.acceptThread.isAlive(), "newLink thread exited");

        // 3a. One-shot transient accept() IOException retries after a bounded delay and
        //     continues accepting subsequent guest connections without spinning or closing.
        resetStubs();
        Activity a3a = new Activity();
        LocalSocket recoveredPeer = new LocalSocket();
        LocalServerSocket.transientAcceptErrors = 1;
        LocalServerSocket.queuedPeer = recoveredPeer;
        CameraLink link3a = new CameraLink(a3a);
        LocalSocket sock3a = LocalSocket.lastCreated;
        LocalServerSocket srv3a = LocalServerSocket.lastCreated;
        check(recoveredPeer.closedLatch.await(2, TimeUnit.SECONDS),
                "listener recovered after one-shot accept error and handled next peer");
        check(srv3a.acceptCalls >= 2 && srv3a.closeCount == 0 && sock3a.closeCount == 0,
                "listener stayed open after recovering from transient accept error");
        link3a.close();
        check(srv3a.closedLatch.await(2, TimeUnit.SECONDS), "recovered srv3a closed on close()");
        check(sock3a.closedLatch.await(2, TimeUnit.SECONDS), "recovered sock3a closed on close()");
        srv3a.acceptThread.join(2000);
        check(!srv3a.acceptThread.isAlive(), "recovered listener thread exited on close()");

        // 3b. Persistent accept() IOException stops after bounded retries (no spin loop),
        //     clears bound before closing, and later close() does not shutdown the closed fd.
        resetStubs();
        Activity a3 = new Activity();
        LocalServerSocket.spontaneousAcceptError = new IOException("persistent listener failure");
        CameraLink link3 = new CameraLink(a3);
        LocalSocket sock3 = LocalSocket.lastCreated;
        LocalServerSocket srv3 = LocalServerSocket.lastCreated;
        check(srv3.closedLatch.await(2, TimeUnit.SECONDS), "persistent error closed srv3");
        check(sock3.closedLatch.await(2, TimeUnit.SECONDS), "persistent error closed sock3");
        srv3.acceptThread.join(2000);
        check(!srv3.acceptThread.isAlive(), "camera-link thread exited without spinning");
        check(srv3.acceptCalls == 4, "accept() stopped after 1 + 3 bounded retries, got " + srv3.acceptCalls);
        check(srv3.closeCount == 1 && sock3.closeCount == 1, "both sockets closed once on persistent exit");
        check(!srv3.closedOutsideAcceptThread && !sock3.closedOutsideAcceptThread,
                "persistent exit closed sockets on accept thread");

        link3.close();
        check(Os.shutdownCount.get() == 0 && !Os.shutdownOnClosedFd,
                "close() after persistent exit must not call Os.shutdown on closed fd");

        // 4a. Constructor failure during bind() closes socket without leaking threads.
        resetStubs();
        Activity a4a = new Activity();
        LocalSocket.failBind = new IOException("bind failed");
        boolean threw = false;
        try {
            new CameraLink(a4a);
        } catch (IOException expected) {
            threw = true;
        }
        check(threw, "bind failure propagated IOException");
        check(LocalSocket.lastCreated.closeCount == 1, "bind failure closed bound socket");
        check(HandlerThread.startedCount.get() == 0 && a4a.cameraManager.registerCount == 0,
                "bind failure left no started threads or callbacks");

        // 4b. Constructor failure during LocalServerSocket creation closes bound socket.
        resetStubs();
        Activity a4b0 = new Activity();
        LocalServerSocket.failConstruct = new IOException("listen failed");
        threw = false;
        try {
            new CameraLink(a4b0);
        } catch (IOException expected) {
            threw = true;
        }
        check(threw, "LocalServerSocket failure propagated IOException");
        check(LocalSocket.lastCreated.closeCount == 1, "LocalServerSocket failure closed bound socket");
        check(HandlerThread.startedCount.get() == 0 && a4b0.cameraManager.registerCount == 0,
                "LocalServerSocket failure left no started threads or callbacks");

        // 4c. Constructor failure after registering availability callback cleans up callback,
        //     already-started HandlerThreads, server socket, and bound socket.
        resetStubs();
        Activity a4b = new Activity();
        HandlerThread.failStartName = "camera-jpeg";
        threw = false;
        try {
            new CameraLink(a4b);
        } catch (RuntimeException expected) {
            threw = true;
        }
        check(threw, "late constructor failure propagated RuntimeException");
        check(LocalServerSocket.lastCreated.closeCount == 1, "late failure closed server socket");
        check(LocalSocket.lastCreated.closeCount == 1, "late failure closed bound socket");
        check(a4b.cameraManager.registerCount == 1 && a4b.cameraManager.unregisterCount == 1,
                "late failure unregistered availability callback");
        check(HandlerThread.startedCount.get() == 2 && HandlerThread.quitCount.get() == 2,
                "late failure quit all started HandlerThreads");
    }
}
"""


def write_stub(root: Path, fqcn: str, body: str) -> None:
    parts = fqcn.split(".")
    pkg = ".".join(parts[:-1])
    cls = parts[-1]
    stripped = body.strip()
    header = f"public class {cls}"
    if stripped.startswith("<"):
        generic, stripped = stripped.split("\n", 1)
        header = f"public class {cls}{generic.strip()}"
        stripped = stripped.strip()
    if stripped.startswith("extends ") or stripped.startswith("implements "):
        first, *rest = stripped.split("\n", 1)
        header = f"{header} {first.strip()}"
        stripped = rest[0].strip() if rest else ""
    out = root / Path(*parts[:-1]) / f"{cls}.java"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(f"package {pkg};\n{header} {{\n{stripped}\n}}\n", encoding="utf-8")


class CameraLinkLifecycleTest(unittest.TestCase):
    def test_listener_lifecycle(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            src = root / "src"
            out = root / "out"
            home = root / "home"
            out.mkdir()
            home.mkdir()
            for fqcn, body in STUBS.items():
                write_stub(src, fqcn, body)
            driver = src / "dev/idroid/panel/CameraLinkLifecycleTest.java"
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
                ["java", "-cp", str(out), "dev.idroid.panel.CameraLinkLifecycleTest", str(home)],
                capture_output=True,
                text=True,
                timeout=15,
            )
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == "__main__":
    unittest.main()
