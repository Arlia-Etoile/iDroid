// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.SurfaceControl;
import android.view.SurfaceView;

import java.util.Arrays;

import org.lsposed.hiddenapibypass.HiddenApiBypass;

/**
 * The display's colour matrix from iOS (Night Shift, True Tone: kernel/hostlink.h color_matrix),
 * set as SurfaceFlinger's colour transform on the layer of the view that shows the panel. That
 * layer holds both the canvas the panel draws and the GPU's layer (app/jni/display.c). When the
 * GPU host applies the matrix in its display pass and reports the baked matrix
 * ({@link DisplayLink#bakedColor}), this layer stays neutral with zero corner radius so
 * SurfaceFlinger keeps the GPU layer on HWC hardware overlay; if iOS updates the matrix while
 * the screen is static, a relative SurfaceFlinger correction (M_target · M_baked^-1) is applied
 * after a short idle debounce until the next GPU frame catches up.
 * Only this app's layer changes; the transform goes when the layer does.
 */
final class ColorTransform {
    private static final String TAG = "iDroidColor";
    private static final float[] NO_TRANSLATION = {0, 0, 0};

    private final ColorTransformState state = new ColorTransformState();
    private final Handler handler = new Handler(Looper.getMainLooper());
    private SurfaceView target;
    private SurfaceControl appliedControl;
    private float[] appliedColumns;
    private Runnable idleTask;
    private long scheduledToken;
    private boolean failed;

    synchronized void set(float[] m) {
        execute(state.setTarget(m));
    }

    /** Updates the matrix baked into the GPU layer's current frame, or null on CPU fallback. */
    synchronized void setGpuBaked(float[] baked) {
        execute(state.setGpuBaked(baked));
    }

    /** The view that shows the panel now (the phone's, or an external display's). */
    synchronized void target(SurfaceView view) {
        boolean changed = target != view;
        if (changed) {
            appliedControl = null;
            appliedColumns = null;
        }
        target = view;
        execute(state.onTargetViewChanged(view != null, changed));
    }

    interface TransactionCommit {
        boolean commit(SurfaceControl.Transaction tx);
    }

    /**
     * Updates the GPU baked matrix and invokes {@code commit} while holding this lock so the
     * parent layer's colour transform and corner radius commit atomically inside the same
     * {@link SurfaceControl.Transaction} as the incoming GPU buffer (or hide). When no
     * SurfaceFlinger transform change is needed, {@code commit} receives {@code null} so the
     * caller stays on its buffer-only native transaction path.
     */
    synchronized boolean applyGpuBakedAtomic(float[] baked, TransactionCommit commit) {
        ColorTransformState.Action action = state.setGpuBaked(baked);
        applyTimer(action);
        SurfaceControl.Transaction tx = null;
        SurfaceControl pendingControl = null;
        float[] pendingColumns = null;
        if (action.applyNow && Build.VERSION.SDK_INT >= 29 && !failed && target != null) {
            SurfaceControl sc = target.getSurfaceControl();
            if (sc != null && sc.isValid()) {
                if (sc == appliedControl && Arrays.equals(action.columns, appliedColumns)) {
                    state.confirmApplied(!action.neutral);
                } else {
                    SurfaceControl.Transaction staged = null;
                    try {
                        staged = new SurfaceControl.Transaction();
                        HiddenApiBypass.invoke(SurfaceControl.Transaction.class, staged,
                                "setColorTransform", sc, action.columns, NO_TRANSLATION);
                        HiddenApiBypass.invoke(SurfaceControl.Transaction.class, staged,
                                "setCornerRadius", sc, action.neutral ? 0f : 1f);
                        tx = staged;
                        staged = null;
                        pendingControl = sc;
                        pendingColumns = action.columns;
                    } catch (Throwable e) {
                        if (staged != null) staged.close();
                        failed = true;
                        Log.w(TAG, "the layer's colour transform cannot be set", e);
                    }
                }
            }
        }
        boolean committed = false;
        try {
            committed = commit.commit(tx);
        } finally {
            if (tx != null) tx.close();
        }
        if (tx != null && committed) {
            appliedControl = pendingControl;
            appliedColumns = pendingColumns;
            state.confirmApplied(!action.neutral);
        }
        return committed;
    }

    private synchronized void onIdleTimeout(long token) {
        if (idleTask != null && token == scheduledToken) idleTask = null;
        execute(state.onIdleTimeout(token));
    }

    private void applyTimer(ColorTransformState.Action action) {
        if (action.cancelPending && idleTask != null) {
            handler.removeCallbacks(idleTask);
            idleTask = null;
        }
        if (action.scheduleDelayMs >= 0 && target != null && Build.VERSION.SDK_INT >= 29 && !failed) {
            final long token = action.token;
            scheduledToken = token;
            idleTask = () -> onIdleTimeout(token);
            handler.postDelayed(idleTask, action.scheduleDelayMs);
        }
    }

    private void execute(ColorTransformState.Action action) {
        applyTimer(action);
        if (action.applyNow) {
            if (applyToSurface(action.columns, action.neutral)) {
                state.confirmApplied(!action.neutral);
            }
        }
    }

    private boolean applyToSurface(float[] columns, boolean neutral) {
        if (Build.VERSION.SDK_INT < 29 || failed || target == null) return false;
        SurfaceControl sc = target.getSurfaceControl();
        if (sc == null || !sc.isValid()) return false;
        if (sc == appliedControl && Arrays.equals(columns, appliedColumns)) return true;
        try (SurfaceControl.Transaction t = new SurfaceControl.Transaction()) {
            HiddenApiBypass.invoke(SurfaceControl.Transaction.class, t, "setColorTransform", sc, columns,
                    NO_TRANSLATION);
            // A hardware composer may take a layer's colour transform and not apply it (Qualcomm's
            // on SM8850: the screen stayed neutral while screenshots, composed by SurfaceFlinger,
            // were tinted). A rounded corner, which the GPU's layer inherits and no composer
            // draws, has SurfaceFlinger compose the panel itself while a non-neutral transform is
            // active here.
            HiddenApiBypass.invoke(SurfaceControl.Transaction.class, t, "setCornerRadius", sc,
                    neutral ? 0f : 1f);
            t.apply();
            appliedControl = sc;
            appliedColumns = columns;
            return true;
        } catch (Throwable e) {
            failed = true;
            Log.w(TAG, "the layer's colour transform cannot be set", e);
            return false;
        }
    }
}
