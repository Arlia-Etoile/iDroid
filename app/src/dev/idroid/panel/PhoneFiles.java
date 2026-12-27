// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.FileObserver;
import android.provider.Settings;
import android.util.Log;
import android.widget.Toast;

import java.io.File;
import java.io.IOException;
import java.util.HashMap;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

/**
 * Keeps Android's Download and Documents folders mirrored with the matching Downloads and
 * Documents folders in iOS's Files app (FolderMirror). Off by default.
 */
final class PhoneFiles {
    private static final String TAG = "iDroid";
    private static final String PREFS = "panel";
    private static final String ENABLED = "mirror_files";
    private static final int CHANGES = FileObserver.CLOSE_WRITE | FileObserver.CREATE | FileObserver.DELETE
            | FileObserver.MOVED_FROM | FileObserver.MOVED_TO;
    private static final String[][] PAIRS = {
            {Environment.DIRECTORY_DOWNLOADS, "Downloads", "downloads-mirror"},
            {Environment.DIRECTORY_DOCUMENTS, "Documents", "documents-mirror"},
    };

    private static PhoneFiles instance;

    private final Context app;
    private final File home;
    private final ScheduledExecutorService work =
            Executors.newSingleThreadScheduledExecutor(r -> new Thread(r, "phone-files"));
    private final Map<String, FileObserver> watches = new HashMap<>();
    private ScheduledFuture<?> next;

    private PhoneFiles(Context c) {
        app = c.getApplicationContext();
        home = Device.current(app).home(app);
    }

    static boolean enabled(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(ENABLED, false);
    }

    static void setEnabled(Context c, boolean on) {
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(ENABLED, on).apply();
    }

    static boolean allowed() {
        return Build.VERSION.SDK_INT >= 30 && Environment.isExternalStorageManager();
    }

    static void request(Activity a) {
        if (Build.VERSION.SDK_INT < 30) return;
        try {
            a.startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    Uri.fromParts("package", a.getPackageName(), null)));
        } catch (ActivityNotFoundException | SecurityException e) {
            try {
                a.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
            } catch (ActivityNotFoundException | SecurityException unavailable) {
                Toast.makeText(a, R.string.share_files_denied, Toast.LENGTH_LONG).show();
            }
        }
    }

    static synchronized void start(Context c) {
        if (!Device.current(c).ios() || !enabled(c) || !allowed()) return;
        if (instance != null) {
            instance.soon(0);
            return;
        }
        instance = new PhoneFiles(c);
        instance.soon(0);
    }

    static synchronized void stop() {
        if (instance == null) return;
        PhoneFiles cur = instance;
        instance = null;
        cur.shutdown();
    }

    private void shutdown() {
        work.execute(() -> {
            for (FileObserver w : watches.values()) w.stopWatching();
            watches.clear();
        });
        work.shutdown();
    }

    private synchronized void soon(long ms) {
        if (work.isShutdown()) return;
        if (next != null) next.cancel(false);
        next = work.schedule(this::look, ms, TimeUnit.MILLISECONDS);
    }

    private void look() {
        try {
            mirror();
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "phone files", e);
        }
    }

    private void mirror() throws IOException {
        File storage = IosFileTree.localStorage(new File(home, "root/private/var/mobile"));
        if (storage == null) return;
        File androidStorage = Environment.getExternalStorageDirectory();
        Set<String> allFolders = new TreeSet<>();
        boolean again = false;
        try {
            for (String[] pair : PAIRS) {
                File android = new File(androidStorage, pair[0]);
                File ios = new File(storage, pair[1]);
                FolderMirror mirror = new FolderMirror(android, ios, new File(home, pair[2])) {
                    @Override
                    void note(String name, Exception e) {
                        Log.w(TAG, "phone files (" + pair[1] + "): skipped: " + e.getMessage());
                    }
                };
                try {
                    if (!android.isDirectory()) android.mkdirs();
                    ios.mkdir();
                    if (mirror.pass()) again = true;
                } catch (IOException | RuntimeException e) {
                    Log.w(TAG, "phone files (" + pair[1] + ")", e);
                } finally {
                    allFolders.addAll(mirror.folders());
                }
            }
            if (again) soon(FolderMirror.QUIET_MS);
        } finally {
            watch(allFolders);
        }
    }

    @SuppressWarnings("deprecation")
    private void watch(Set<String> folders) {
        watches.entrySet().removeIf(w -> {
            if (folders.contains(w.getKey())) return false;
            w.getValue().stopWatching();
            return true;
        });
        for (String folder : folders) {
            if (watches.containsKey(folder)) continue;
            FileObserver w = new FileObserver(folder, CHANGES) {
                @Override
                public void onEvent(int event, String name) {
                    if (name != null && !FolderMirror.skipped(name)) soon(FolderMirror.QUIET_MS + 100);
                }
            };
            w.startWatching();
            watches.put(folder, w);
        }
    }
}
