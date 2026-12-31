// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.accessibilityservice.AccessibilityService;
import android.content.Intent;
import android.view.KeyEvent;
import android.view.accessibility.AccessibilityEvent;

/**
 * Hands a physical keyboard to macOS without Shizuku or root. Android offers an accessibility
 * service each key before the shortcuts of its own (Meta+A, +H, +N...), which reach no app
 * otherwise. The service asks for nothing else: no events, no window content. It takes keys only
 * while KeyboardCapture wants them: opted in, with macOS in front.
 */
public final class KeyAccessService extends AccessibilityService {
    static boolean running;  // main thread

    @Override
    protected void onServiceConnected() { set(true); }

    @Override
    public boolean onUnbind(Intent intent) {
        set(false);
        return false;
    }

    private static void set(boolean on) {
        running = on;
        if (!on) KeyboardCapture.serviceStopped();
        KeyboardCapture.statusChanged();
    }

    @Override
    protected boolean onKeyEvent(KeyEvent e) { return KeyboardCapture.key(e); }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent e) { }

    @Override
    public void onInterrupt() { }
}
