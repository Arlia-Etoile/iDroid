# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
EXT_DISP = ROOT / "app/src/dev/idroid/panel/ExternalDisplay.java"

STUBS = {
    "android/annotation/TargetApi.java": """
package android.annotation;
public @interface TargetApi { int value(); }
""",
    "android/app/Activity.java": """
package android.app;
import android.content.Context;
import android.view.Display;
import android.view.WindowManager;
public class Activity extends Context {
    public boolean isFinishing() { return false; }
    public boolean isDestroyed() { return false; }
    public Display getDisplay() { return new Display(Display.DEFAULT_DISPLAY); }
    public WindowManager getWindowManager() { return new WindowManager(); }
}
""",
    "android/app/Presentation.java": """
package android.app;
import android.content.Context;
import android.content.DialogInterface;
import android.os.Bundle;
import android.view.Display;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.Window;
public class Presentation {
    private final Context ctx;
    public Presentation(Context c, Display d) { this.ctx = c; }
    public Context getContext() { return ctx; }
    protected void onCreate(Bundle b) {}
    protected void onStop() {}
    public void show() {}
    public void dismiss() {}
    public boolean isShowing() { return false; }
    public Display getDisplay() { return null; }
    public Window getWindow() { return new Window(); }
    public void setContentView(View v) {}
    public void setCancelable(boolean c) {}
    public void setCanceledOnTouchOutside(boolean c) {}
    public void setOnDismissListener(DialogInterface.OnDismissListener l) {}
    public boolean dispatchKeyEvent(KeyEvent e) { return false; }
    public boolean dispatchGenericMotionEvent(MotionEvent e) { return false; }
    public boolean dispatchTouchEvent(MotionEvent e) { return false; }
    public void onBackPressed() {}
    public void onWindowFocusChanged(boolean f) {}
}
""",
    "android/content/DialogInterface.java": """
package android.content;
public interface DialogInterface {
    interface OnDismissListener { void onDismiss(DialogInterface d); }
}
""",
    "android/content/Context.java": """
package android.content;
import android.hardware.display.DisplayManager;
public class Context {
    public DisplayManager dm;
    @SuppressWarnings("unchecked")
    public <T> T getSystemService(Class<T> cls) {
        if (cls == DisplayManager.class) return (T) dm;
        return null;
    }
}
""",
    "android/graphics/Color.java": """
package android.graphics;
public class Color { public static final int BLACK = 0xFF000000; }
""",
    "android/graphics/Rect.java": """
package android.graphics;
public class Rect { public int width() { return 0; } public int height() { return 0; } }
""",
    "android/graphics/drawable/ColorDrawable.java": """
package android.graphics.drawable;
public class ColorDrawable { public ColorDrawable(int c) {} }
""",
    "android/util/DisplayMetrics.java": """
package android.util;
public class DisplayMetrics { public int widthPixels = 1920; public int heightPixels = 1080; }
""",
    "android/view/PointerIcon.java": """
package android.view;
import android.content.Context;
public class PointerIcon {
    public static final int TYPE_NULL = 0;
    public static PointerIcon getSystemIcon(Context c, int type) { return new PointerIcon(); }
}
""",
    "android/hardware/display/DisplayManager.java": """
package android.hardware.display;
import android.os.Handler;
import android.view.Display;
public class DisplayManager {
    public static final String DISPLAY_CATEGORY_PRESENTATION = "pres";
    public interface DisplayListener {
        void onDisplayAdded(int id);
        void onDisplayRemoved(int id);
        void onDisplayChanged(int id);
    }
    public boolean throwOnRegister;
    public boolean throwOnUnregister;
    public int registerCalls;
    public int unregisterCalls;
    public Display getDisplay(int id) { return null; }
    public Display[] getDisplays(String category) { return new Display[0]; }
    public void registerDisplayListener(DisplayListener l, Handler h) {
        registerCalls++;
        if (throwOnRegister) throw new SecurityException("register denied");
    }
    public void unregisterDisplayListener(DisplayListener l) {
        unregisterCalls++;
        if (throwOnUnregister) throw new IllegalStateException("unregister failed");
    }
}
""",
    "android/os/Build.java": """
package android.os;
public class Build {
    public static final class VERSION { public static final int SDK_INT = 35; }
}
""",
    "android/os/Bundle.java": """
package android.os;
public class Bundle {}
""",
    "android/os/Handler.java": """
package android.os;
public class Handler {
    public Handler(Looper l) {}
    public boolean postDelayed(Runnable r, long ms) { return true; }
    public void removeCallbacks(Runnable r) {}
}
""",
    "android/os/Looper.java": """
package android.os;
public class Looper {
    public static Looper getMainLooper() { return new Looper(); }
}
""",
    "android/view/Display.java": """
package android.view;
import android.util.DisplayMetrics;
public class Display {
    public static final int DEFAULT_DISPLAY = 0;
    public static final int INVALID_DISPLAY = -1;
    public static final int STATE_OFF = 1;
    private final int id;
    public Display(int id) { this.id = id; }
    public int getDisplayId() { return id; }
    public int getState() { return 2; }
    public String getName() { return "External"; }
    public void getRealMetrics(DisplayMetrics m) {}
    public Mode getMode() { return new Mode(); }
    public static class Mode {
        public int getPhysicalWidth() { return 1920; }
        public int getPhysicalHeight() { return 1080; }
        public float getRefreshRate() { return 60f; }
    }
}
""",
    "android/view/KeyEvent.java": """
package android.view;
public class KeyEvent {}
""",
    "android/view/MotionEvent.java": """
package android.view;
public class MotionEvent {}
""",
    "android/view/SurfaceHolder.java": """
package android.view;
import android.graphics.Rect;
public interface SurfaceHolder {
    interface Callback {
        void surfaceCreated(SurfaceHolder h);
        void surfaceChanged(SurfaceHolder h, int f, int w, int ht);
        void surfaceDestroyed(SurfaceHolder h);
    }
    void addCallback(Callback cb);
    Surface getSurface();
    Rect getSurfaceFrame();
}
""",
    "android/view/Surface.java": """
package android.view;
public class Surface {}
""",
    "android/view/SurfaceView.java": """
package android.view;
import android.content.Context;
public class SurfaceView extends View {
    public SurfaceView(Context c) { super(c); }
    public SurfaceHolder getHolder() { return null; }
}
""",
    "android/view/View.java": """
package android.view;
import android.content.Context;
public class View {
    public static final int SYSTEM_UI_FLAG_FULLSCREEN = 1;
    public static final int SYSTEM_UI_FLAG_HIDE_NAVIGATION = 2;
    public static final int SYSTEM_UI_FLAG_IMMERSIVE_STICKY = 4;
    public static final int SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN = 8;
    public static final int SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION = 16;
    public static final int SYSTEM_UI_FLAG_LAYOUT_STABLE = 32;
    public View(Context c) {}
    public void setBackgroundColor(int c) {}
    public void setFocusable(boolean f) {}
    public void setFocusableInTouchMode(boolean f) {}
    public boolean requestFocus() { return true; }
    public void setOnTouchListener(OnTouchListener l) {}
    public void setOnGenericMotionListener(OnGenericMotionListener l) {}
    public void setSystemUiVisibility(int f) {}
    public void setPointerIcon(PointerIcon icon) {}
    public void setKeepScreenOn(boolean keep) {}
    public boolean postDelayed(Runnable r, long ms) { return true; }
    public boolean removeCallbacks(Runnable r) { return true; }
    public void setOnApplyWindowInsetsListener(OnApplyWindowInsetsListener l) {}
    public WindowInsets onApplyWindowInsets(WindowInsets i) { return i; }
    public int getWidth() { return 100; }
    public int getHeight() { return 100; }
    public WindowInsetsController getWindowInsetsController() { return null; }
    public interface OnTouchListener { boolean onTouch(View v, MotionEvent e); }
    public interface OnGenericMotionListener { boolean onGenericMotion(View v, MotionEvent e); }
    public interface OnApplyWindowInsetsListener { WindowInsets onApplyWindowInsets(View v, WindowInsets i); }
}
""",
    "android/view/Window.java": """
package android.view;
import android.graphics.drawable.ColorDrawable;
public class Window {
    public static final int FEATURE_NO_TITLE = 1;
    public boolean requestFeature(int f) { return true; }
    public View getDecorView() { return new View(null); }
    public View peekDecorView() { return new View(null); }
    public void clearFlags(int f) {}
    public WindowManager.LayoutParams getAttributes() { return new WindowManager.LayoutParams(); }
    public void setAttributes(WindowManager.LayoutParams p) {}
    public void setDecorFitsSystemWindows(boolean b) {}
    public void setBackgroundDrawable(ColorDrawable d) {}
    public void setLayout(int w, int h) {}
    public void addFlags(int f) {}
    public WindowInsetsController getInsetsController() { return null; }
}
""",
    "android/view/WindowInsets.java": """
package android.view;
public class WindowInsets {
    public boolean isVisible(int type) { return false; }
    public static final class Type {
        public static int systemBars() { return 1; }
        public static int statusBars() { return 2; }
        public static int navigationBars() { return 4; }
    }
}
""",
    "android/view/WindowInsetsController.java": """
package android.view;
public interface WindowInsetsController {
    int BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE = 2;
    void hide(int types);
    void setSystemBarsBehavior(int behavior);
}
""",
    "android/view/WindowManager.java": """
package android.view;
public class WindowManager {
    public static class InvalidDisplayException extends RuntimeException {}
    public static class LayoutParams {
        public static final int MATCH_PARENT = -1;
        public static final int FLAG_KEEP_SCREEN_ON = 128;
        public static final int FLAG_NOT_FOCUSABLE = 8;
        public static final int FLAG_ALT_FOCUSABLE_IM = 131072;
        public int layoutInDisplayCutoutMode;
        public static final int LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES = 1;
    }
    public Display getDefaultDisplay() { return new Display(Display.DEFAULT_DISPLAY); }
}
""",
    "android/widget/FrameLayout.java": """
package android.widget;
import android.content.Context;
import android.view.View;
public class FrameLayout extends View {
    public FrameLayout(Context c) { super(c); }
    public void addView(View v, LayoutParams p) {}
    public static class LayoutParams {
        public static final int MATCH_PARENT = -1;
        public LayoutParams(int w, int h) {}
    }
}
""",
    "dev/idroid/panel/Device.java": """
package dev.idroid.panel;
import android.content.Context;
enum Device {
    PHONE, TV;
    static Device current(Context c) { return PHONE; }
}
""",
    "dev/idroid/panel/PanelView.java": """
package dev.idroid.panel;
import android.view.Display;
import android.view.SurfaceView;
final class PanelView {
    void attachExternal(SurfaceView v, Display d) {}
    void detachExternal(SurfaceView v) {}
    void setExternalSurface(SurfaceView v, int w, int h) {}
}
""",
}

HARNESS = """
package dev.idroid.panel;

import android.app.Activity;
import android.hardware.display.DisplayManager;
import android.view.KeyEvent;
import android.view.MotionEvent;

public class ExternalDisplayLifecycleHarness {
    static final class TrackingHost implements ExternalDisplay.Host {
        int notifyCalls;
        @Override public void onExternalDisplayChanged(boolean a, boolean act, String l) { notifyCalls++; }
        @Override public boolean onKey(KeyEvent e) { return false; }
        @Override public boolean onPointer(MotionEvent e, int w, int h, boolean t) { return false; }
        @Override public void onBack() {}
        @Override public void onFocus(boolean f) {}
    }

    public static void main(String[] args) {
        Activity activity = new Activity();
        DisplayManager dm = new DisplayManager();
        activity.dm = dm;
        TrackingHost host = new TrackingHost();
        ExternalDisplay ext = new ExternalDisplay(activity, new PanelView(), host);

        // 1. If registerDisplayListener throws, started stays false so stop() does not unregister and start() can retry.
        dm.throwOnRegister = true;
        boolean threw = false;
        try {
            ext.start();
        } catch (SecurityException expected) {
            threw = true;
        }
        if (!threw) throw new AssertionError("expected SecurityException");
        ext.stop();
        if (dm.unregisterCalls != 0) {
            throw new AssertionError("must not unregister listener that failed to register");
        }

        // 2. Subsequent start() succeeds after previous failure.
        dm.throwOnRegister = false;
        ext.start();
        if (dm.registerCalls != 2) throw new AssertionError("expected retry start() to register");

        // 3. Even if unregisterDisplayListener throws in stop(), notifyListener still runs.
        int notifiesBefore = host.notifyCalls;
        dm.throwOnUnregister = true;
        boolean stopThrew = false;
        try {
            ext.stop();
        } catch (IllegalStateException expected) {
            stopThrew = true;
        }
        if (!stopThrew) throw new AssertionError("expected IllegalStateException from unregister");
        if (host.notifyCalls != notifiesBefore + 1) {
            throw new AssertionError("expected notifyListener called in finally even on unregister exception");
        }
    }
}
"""


class ExternalDisplayLifecycleTest(unittest.TestCase):
    def test_external_display_listener_rollback_and_stop_cleanup(self):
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
            harness = src / "dev/idroid/panel/ExternalDisplayLifecycleHarness.java"
            harness.parent.mkdir(parents=True, exist_ok=True)
            harness.write_text(HARNESS, encoding="utf-8")
            sources = [str(p) for p in src.rglob("*.java")] + [str(EXT_DISP)]
            compile_res = subprocess.run(
                [javac, "--release", "8", "-encoding", "UTF-8", "-Xlint:-options", "-nowarn",
                 "-d", str(classes), *sources],
                capture_output=True, text=True,
            )
            self.assertEqual(compile_res.returncode, 0, compile_res.stderr)
            run_res = subprocess.run(
                [java, "-cp", str(classes), "dev.idroid.panel.ExternalDisplayLifecycleHarness"],
                capture_output=True, text=True,
            )
            self.assertEqual(run_res.returncode, 0, run_res.stderr + run_res.stdout)


if __name__ == "__main__":
    unittest.main()
