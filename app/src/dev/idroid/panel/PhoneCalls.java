// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ContentValues;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.provider.CallLog;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.Set;

/**
 * Numbers dialled in iOS's Phone are called by Android, whose own call screen shows the call, and
 * both call logs have the calls of both (Calls.m does iOS's side).
 */
final class PhoneCalls extends PhoneSync.Part {
    private static final String TAG = "iDroid";
    private static final int MOST = 500;
    static final String[] PERMISSIONS = {"android.permission.CALL_PHONE", "android.permission.READ_CALL_LOG",
            "android.permission.WRITE_CALL_LOG"};

    private final File record;
    private final Map<String, String> made = new HashMap<>();  // iOS's own calls in Android's log: their keys there
    private final Set<String> logged = new HashSet<>();        // Android's log: all of its keys
    private final Runnable tell = this::tell;
    private final Closeable changes;

    PhoneCalls(PhoneSync sync) {
        super(sync);
        record = new File(sync.home, "calls-mirror");
        load();
        changes = sync.watch(CallLog.Calls.CONTENT_URI, tell);
    }

    @Override
    void refresh() {
        tell();
    }

    @Override
    void stop() {
        try {
            changes.close();
        } catch (IOException e) {
            // it only stops watching
        }
        sync.handler.removeCallbacks(tell);
    }

    @Override
    void received(JSONObject m) throws JSONException {
        switch (m.optString("type")) {
            case "dial":
                call(m.getString("number"));
                break;
            case "calls-made":
                take(m.getJSONArray("calls"));
                break;
            default:
        }
    }

    /** What a phone can dial, of what iOS gave: "" if it is no number. */
    static String dialled(String number) {
        StringBuilder s = new StringBuilder();
        for (char c : number.toCharArray()) {
            if (c >= '0' && c <= '9' || c == '*' || c == '#' || c == ',' || c == ';' || c == '+' && s.length() == 0) s.append(c);
            else if (" -().\u00a0\u202a\u202c\u2011".indexOf(c) < 0) return "";
        }
        return s.toString();
    }

    private void call(String number) {
        String to = dialled(number);
        if (to.isEmpty()) return;
        Uri uri = Uri.fromParts("tel", to, null);
        try {
            if (android.os.Process.myUid() == 0) {
                int user = android.system.Os.stat(sync.home.getPath()).st_uid / 100_000;
                new ProcessBuilder("/system/bin/am", "start", "--user", String.valueOf(user), "-a", Intent.ACTION_CALL, "-d", uri.toString())
                        .redirectErrorStream(true).redirectOutput(new File("/dev/null")).start();
            } else {
                app.startActivity(new Intent(Intent.ACTION_CALL, uri).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
            }
        } catch (IOException | android.system.ErrnoException | RuntimeException e) {
            Log.w(TAG, "phone calls: not dialled", e);
        }
    }

    private static String key(String number, long date) {
        return number + "|" + date;
    }

    private void tell() {
        JSONArray calls = new JSONArray();
        Set<String> theirs = new HashSet<>(made.values());
        String[] columns = {CallLog.Calls.NUMBER, CallLog.Calls.DATE, CallLog.Calls.DURATION, CallLog.Calls.TYPE,
                CallLog.Calls.CACHED_NAME, CallLog.Calls.NEW};
        try (Cursor c = app.getContentResolver().query(CallLog.Calls.CONTENT_URI, columns, null, null, "date DESC")) {
            if (c == null) return;
            logged.clear();
            while (c.moveToNext()) {
                String number = c.isNull(0) ? "" : c.getString(0);
                int type = c.getInt(3);
                boolean outgoing = type == CallLog.Calls.OUTGOING_TYPE;
                String key = key(number, c.getLong(1));
                logged.add(key);
                if (theirs.contains(key) || type == CallLog.Calls.VOICEMAIL_TYPE || type == CallLog.Calls.BLOCKED_TYPE
                        || calls.length() == MOST) continue;
                calls.put(new JSONObject().put("key", key).put("number", number).put("date", c.getLong(1)).put("duration", c.getLong(2))
                        .put("outgoing", outgoing).put("name", c.isNull(4) ? "" : c.getString(4))
                        .put("answered", outgoing ? c.getLong(2) > 0
                                : type == CallLog.Calls.INCOMING_TYPE || type == CallLog.Calls.ANSWERED_EXTERNALLY_TYPE)
                        .put("new", type == CallLog.Calls.MISSED_TYPE && c.getInt(5) != 0));
            }
            sync.send(PhoneSync.message("calls").put("calls", calls));
        } catch (JSONException | RuntimeException e) {
            Log.w(TAG, "phone calls: no call log", e);
        }
    }

    /** iOS's own calls: those Android's log has not had. */
    private void take(JSONArray calls) throws JSONException {
        Map<String, String> now = new HashMap<>();
        for (int i = 0; i < calls.length(); i++) {
            JSONObject o = calls.getJSONObject(i);
            String id = o.getString("id"), known = made.get(id);
            if (known == null) {
                boolean outgoing = o.getBoolean("outgoing"), answered = o.getBoolean("answered");
                ContentValues v = new ContentValues();
                v.put(CallLog.Calls.NUMBER, o.getString("number"));
                v.put(CallLog.Calls.DATE, o.getLong("date"));
                v.put(CallLog.Calls.DURATION, o.getLong("duration"));
                v.put(CallLog.Calls.TYPE, outgoing ? CallLog.Calls.OUTGOING_TYPE : answered ? CallLog.Calls.INCOMING_TYPE : CallLog.Calls.MISSED_TYPE);
                v.put(CallLog.Calls.NEW, 0);
                v.put(CallLog.Calls.IS_READ, 1);
                known = key(o.getString("number"), o.getLong("date"));
                made.put(id, known);
                try {
                    if (app.getContentResolver().insert(CallLog.Calls.CONTENT_URI, v) == null) known = null;
                } catch (RuntimeException e) {
                    Log.w(TAG, "phone calls: not in Android's log", e);
                    known = null;
                }
            }
            if (known != null) now.put(id, known);
        }
        // One deleted in iOS alone stays in Android's log, and is still not Android's.
        for (Map.Entry<String, String> e : made.entrySet())
            if (logged.contains(e.getValue())) now.putIfAbsent(e.getKey(), e.getValue());
        boolean changed = !now.equals(made) || !record.exists();
        made.clear();
        made.putAll(now);
        if (changed) save();
    }

    private void load() {
        try {
            JSONObject o = new JSONObject(new String(Files.readAllBytes(record.toPath()), StandardCharsets.UTF_8));
            for (java.util.Iterator<String> i = o.keys(); i.hasNext(); ) {
                String id = i.next();
                made.put(id, o.getString(id));
            }
        } catch (IOException | JSONException e) {
            made.clear();  // the first time
        }
    }

    private void save() {
        File next = new File(record.getPath() + ".new");
        try {
            Files.write(next.toPath(), new JSONObject(made).toString().getBytes(StandardCharsets.UTF_8));
            Files.move(next.toPath(), record.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException e) {
            Log.w(TAG, "phone calls", e);
        }
    }
}
