// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.database.ContentObserver;
import android.net.Uri;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.Closeable;
import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Bridges Android phone calls and SMS/MMS with iOS over idroid-sync's Unix socket (guest/sync).
 * Each message is a little-endian 32-bit length followed by UTF-8 JSON with a "type" field.
 * Both switches are off by default.
 */
final class PhoneSync implements Runnable {
    private static final String TAG = "iDroid";
    private static final String SOCKET = "root/private/var/tmp/idroid-sync.sock";
    private static final int MAX_MESSAGE = 16 << 20;
    private static final long RETRY_MS = 1000;
    private static final long WATCH_DEBOUNCE_MS = 1500;

    enum Share {
        CALLS("share-calls", R.string.share_calls, R.string.share_calls_detail,
                Manifest.permission.CALL_PHONE, Manifest.permission.READ_CALL_LOG, Manifest.permission.WRITE_CALL_LOG),
        MESSAGES("share-messages", R.string.share_messages, R.string.share_messages_detail,
                Manifest.permission.READ_SMS, Manifest.permission.SEND_SMS, Manifest.permission.READ_CONTACTS);

        final String key;
        final int title, detail;
        final String[] permissions;

        Share(String key, int title, int detail, String... permissions) {
            this.key = key;
            this.title = title;
            this.detail = detail;
            this.permissions = permissions;
        }

        boolean on(Context c) {
            return c.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(key, false);
        }

        void set(Context c, boolean on) {
            c.getSharedPreferences("panel", Context.MODE_PRIVATE).edit().putBoolean(key, on).apply();
        }

        boolean allowed(Context c) {
            for (String p : permissions)
                if (c.checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) return false;
            return true;
        }

        void request(Activity a, int request) {
            a.requestPermissions(permissions, request);
        }
    }

    abstract static class Part {
        final Context app;
        final PhoneSync sync;

        Part(PhoneSync sync) {
            this.sync = sync;
            app = sync.app;
        }

        abstract void refresh();

        void received(JSONObject message) throws JSONException { }

        void stop() { }
    }

    private static PhoneSync running;

    final Context app;
    final Handler handler;
    final File home;
    private final List<Part> parts = new ArrayList<>();
    private volatile HostSocket socket;

    private PhoneSync(Context c, File home) {
        app = c;
        this.home = home;
        HandlerThread t = new HandlerThread("phone-sync");
        t.start();
        handler = new Handler(t.getLooper());
        new Thread(this, "phone-sync-link").start();
    }

    static boolean anyOn(Context c) {
        for (Share s : Share.values()) if (s.on(c)) return true;
        return false;
    }

    static synchronized void start(Context c) {
        if (Device.current(c) != Device.PHONE) return;
        Context app = c.getApplicationContext();
        if (running == null) {
            if (!anyOn(app)) return;
            running = new PhoneSync(app, Device.PHONE.home(app));
        }
        running.configure();
    }

    static synchronized void changed(Context c) {
        start(c);
        if (running != null) running.configure();
    }

    static JSONObject message(String type) throws JSONException {
        return new JSONObject().put("type", type);
    }

    Closeable watch(Uri uri, Runnable changed) {
        ContentObserver observer = new ContentObserver(handler) {
            @Override
            public void onChange(boolean self) {
                handler.removeCallbacks(changed);
                handler.postDelayed(changed, WATCH_DEBOUNCE_MS);
            }
        };
        app.getContentResolver().registerContentObserver(uri, true, observer);
        return () -> app.getContentResolver().unregisterContentObserver(observer);
    }

    void close(Closeable c) {
        if (c == null) return;
        try {
            c.close();
        } catch (IOException e) {
            // closing observer
        }
    }

    private void configure() {
        handler.post(() -> {
            reconcile(Share.CALLS, PhoneCalls.class);
            reconcile(Share.MESSAGES, PhoneMessages.class);
            for (Part p : parts) p.refresh();
        });
    }

    private void reconcile(Share s, Class<? extends Part> cls) {
        Part existing = null;
        for (Part p : parts) if (cls.isInstance(p)) { existing = p; break; }
        boolean want = s.on(app) && s.allowed(app);
        if (want && existing == null) {
            Part created = s == Share.CALLS ? new PhoneCalls(this) : new PhoneMessages(this);
            parts.add(created);
        } else if (!want && existing != null) {
            parts.remove(existing);
            existing.stop();
        }
    }

    synchronized boolean send(JSONObject msg) {
        HostSocket s = socket;
        if (s == null) return false;
        byte[] data = msg.toString().getBytes(StandardCharsets.UTF_8);
        if (data.length > MAX_MESSAGE) return false;
        byte[] hdr = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(data.length).array();
        try {
            s.getOutputStream().write(hdr);
            s.getOutputStream().write(data);
            s.getOutputStream().flush();
            return true;
        } catch (IOException e) {
            s.close();
            socket = null;
            return false;
        }
    }

    @Override
    public void run() {
        File path = new File(home, SOCKET);
        while (true) {
            try (HostSocket s = HostSocket.connect(path)) {
                socket = s;
                handler.post(() -> { for (Part p : parts) p.refresh(); });
                DataInputStream in = new DataInputStream(s.getInputStream());
                byte[] hdr = new byte[4];
                while (true) {
                    in.readFully(hdr);
                    int len = ByteBuffer.wrap(hdr).order(ByteOrder.LITTLE_ENDIAN).getInt();
                    if (len <= 0 || len > MAX_MESSAGE) break;
                    byte[] body = new byte[len];
                    in.readFully(body);
                    JSONObject msg = new JSONObject(new String(body, StandardCharsets.UTF_8));
                    handler.post(() -> {
                        for (Part p : parts) {
                            try {
                                p.received(msg);
                            } catch (JSONException | RuntimeException e) {
                                Log.w(TAG, "phone sync received", e);
                            }
                        }
                    });
                }
            } catch (IOException | JSONException e) {
                // wait for guest daemon
            } finally {
                socket = null;
            }
            try {
                Thread.sleep(RETRY_MS);
            } catch (InterruptedException e) {
                return;
            }
        }
    }
}
