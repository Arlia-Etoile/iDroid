// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ContentValues;
import android.content.Context;
import android.content.ContextWrapper;
import android.database.Cursor;
import android.net.Uri;
import android.os.SystemClock;
import android.provider.Telephony;
import android.telephony.SmsManager;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.UUID;

/**
 * Text messages: Android's appear in iOS's Messages, and those written there are sent by Android,
 * which stores them as its own (Messages.m does iOS's side). Android's store is the one that
 * counts: what is deleted there goes from iOS too, and not the other way round.
 */
final class PhoneMessages extends PhoneSync.Part {
    private static final String TAG = "iDroid";
    private static final int MOST = 2000, AT_ONCE = 50;
    private static final long NEW_MS = 5 * 60_000;    // younger ones are announced in iOS
    private static final long SENDING_MS = 3 * 60_000;
    static final String[] PERMISSIONS = {"android.permission.READ_SMS", "android.permission.SEND_SMS"};

    private static final String OURS = "-";

    /** One that iOS has of Android's: the name iOS knows it by, and whether it was told that it is read. */
    private static final class Known {
        final String uuid;  // after OURS for one written in iOS, which has its own for it
        boolean read;

        Known(String uuid, boolean read) {
            this.uuid = uuid;
            this.read = read;
        }
    }

    /** One that Android is sending for iOS. */
    private static final class Sending {
        long id, since, date;  // iOS's number for it; when it began, by SystemClock and by the calendar
        String text;           // null for a multimedia message
        File pdu;              // and that
    }

    private static final class Message {
        String key, with = "", text = "";
        long date;
        boolean mine, read, failed;

        boolean rich() {
            return key.startsWith("mms:");
        }

        /** The same whenever it is asked: iOS knows by it that it has this one. */
        String uuid() {
            return UUID.nameUUIDFromBytes(("idroid|" + key + "|" + date).getBytes(StandardCharsets.UTF_8)).toString().toUpperCase(Locale.ROOT);
        }
    }

    private final File record;
    private final Map<String, Known> known = new HashMap<>();
    private final Map<String, Known> told = new HashMap<>();  // sent to iOS, which has not said it has taken them
    private final List<Sending> sending = new ArrayList<>();
    private final Runnable tell = this::tell;
    private final Closeable changes;
    private Set<String> watched = new HashSet<>();  // what iOS was told Android has as unread

    PhoneMessages(PhoneSync sync) {
        super(sync);
        record = new File(sync.home, "messages-mirror");
        load();
        changes = PhoneHelper.watch(sync, Telephony.MmsSms.CONTENT_URI, tell,
                "/data/user/0/com.android.providers.telephony/databases",  // where it keeps them once unlocked
                "/data/user_de/0/com.android.providers.telephony/databases");
    }

    @Override
    void refresh() {
        told.clear();
        watched.clear();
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
            case "message-taken":
                JSONArray ids = m.getJSONArray("ids");
                for (int i = 0; i < ids.length(); i++) {
                    Known one = told.remove(ids.getString(i));
                    if (one != null) known.put(ids.getString(i), one);
                }
                save();
                sync.handler.post(tell);  // the next ones, or one read meanwhile
                break;
            case "message-seen":
                seen(m.getJSONArray("uuids"));
                break;
            case "message-send":
                send(m);
                break;
            default:
        }
    }

    private void query(List<Message> out, Uri uri, String kind, String where, String... columns) {
        try (Cursor c = app.getContentResolver().query(uri, columns, where, null, "date DESC LIMIT " + MOST)) {
            while (c != null && c.moveToNext()) {
                Message m = new Message();
                m.key = kind + c.getLong(0);
                m.date = c.getLong(1) * (m.rich() ? 1000 : 1);
                m.mine = c.getInt(2) != 1;  // the inbox, in both
                m.failed = c.getInt(2) == 5;
                m.read = m.mine || c.getInt(3) != 0;
                if (!m.rich()) {
                    m.with = c.isNull(4) ? "" : c.getString(4);
                    m.text = c.isNull(5) ? "" : c.getString(5);
                }
                out.add(m);
            }
        }
    }

    private void tell() {
        try {
            List<Message> all = new ArrayList<>();
            query(all, Telephony.Sms.CONTENT_URI, "sms:", "type IN (1, 2, 5)", "_id", "date", "type", "read", "address", "body");
            // 132 is a message that was received, 128 one that was sent; others are only about messages.
            query(all, Telephony.Mms.CONTENT_URI, "mms:", "msg_box IN (1, 2, 5) AND m_type IN (128, 132)", "_id", "date", "msg_box", "read");
            boolean changed = settle(all) | replaced(all);
            JSONArray before = new JSONArray(), read = new JSONArray();
            Set<String> there = new HashSet<>();
            for (Message m : all) {
                there.add(m.key);
                Known one = known.get(m.key);
                if (one != null && !one.read && m.read) {
                    read.put(one.uuid);
                    one.read = changed = true;
                }
                if (one != null || told.containsKey(m.key) || m.failed) continue;
                boolean announced = !m.read && System.currentTimeMillis() - m.date < NEW_MS;
                if (!announced && before.length() == AT_ONCE) continue;  // with the next ones
                JSONArray parts = m.rich() ? parts(m, announced) : null;
                if (m.with.isEmpty()) continue;
                JSONObject o = new JSONObject().put("id", m.key).put("uuid", m.uuid()).put("date", m.date / 1000).put("text", m.text);
                told.put(m.key, new Known(m.uuid(), m.read));
                if (announced) {
                    if (parts != null) o.put("parts", parts);
                    sync.send(o.put("type", "message").put("from", m.with));
                } else {
                    before.put(o.put("with", m.with).put("mine", m.mine).put("read", m.read));
                }
            }
            if (before.length() > 0) sync.send(PhoneSync.message("message-history").put("messages", before));
            if (read.length() > 0) sync.send(PhoneSync.message("message-read").put("uuids", read));
            if (all.size() < MOST) changed |= gone(there);
            if (changed) save();
            Set<String> unread = new HashSet<>();
            for (Known one : known.values()) if (!one.read) unread.add(one.uuid);
            if (!unread.equals(watched) && sync.send(PhoneSync.message("message-unread").put("uuids", new JSONArray(unread)))) watched = unread;
        } catch (JSONException | RuntimeException e) {
            Log.w(TAG, "phone messages: not read", e);
        }
    }

    /** Android gives the number of the newest message, once that is deleted, to the next one. */
    private boolean replaced(List<Message> all) throws JSONException {
        JSONArray uuids = new JSONArray();
        boolean changed = false;
        for (Message m : all) {
            Known one = known.get(m.key);
            if (one == null || one.uuid.endsWith(m.uuid())) continue;
            if (!one.uuid.startsWith(OURS)) uuids.put(one.uuid);
            known.remove(m.key);
            changed = true;
        }
        if (uuids.length() > 0) sync.send(PhoneSync.message("message-gone").put("uuids", uuids));
        return changed;
    }

    /** Tells iOS which were deleted in Android; but not if most went at once, as with a store that is not there. */
    private boolean gone(Set<String> there) throws JSONException {
        List<String> gone = new ArrayList<>();
        for (String key : known.keySet()) if (!there.contains(key)) gone.add(key);
        if (gone.isEmpty() || there.isEmpty() || gone.size() > 20 && gone.size() > known.size() / 2) return false;
        JSONArray uuids = new JSONArray();
        for (String key : gone) {
            String uuid = known.remove(key).uuid;
            if (!uuid.startsWith(OURS)) uuids.put(uuid);
        }
        if (uuids.length() > 0) sync.send(PhoneSync.message("message-gone").put("uuids", uuids));
        return true;
    }

    /** A multimedia message's other side, text and, for one to be announced, the files it has. */
    private JSONArray parts(Message m, boolean files) throws JSONException {
        String id = m.key.substring(4);
        try (Cursor c = app.getContentResolver().query(Uri.parse("content://mms/" + id + "/addr"), new String[] {"address", "type"}, null, null, null)) {
            while (c != null && c.moveToNext())  // PduHeaders.TO and FROM
                if (c.getInt(1) == (m.mine ? 151 : 137) && m.with.isEmpty() && !c.isNull(0)) m.with = c.getString(0);
        }
        JSONArray out = new JSONArray();
        StringBuilder text = new StringBuilder();
        try (Cursor c = app.getContentResolver().query(Uri.parse("content://mms/part"), new String[] {"_id", "ct", "text"}, "mid=" + id, null, "seq, _id")) {
            while (c != null && c.moveToNext()) {
                String type = c.isNull(1) ? "" : c.getString(1);
                if (type.equals("application/smil")) continue;
                if (type.equals("text/plain")) {
                    if (!c.isNull(2)) text.append(text.length() > 0 ? "\n" : "").append(c.getString(2));
                } else if (!files) {
                    text.append(text.length() > 0 ? "\n" : "").append("\uD83D\uDCCE");  // a paper clip: it is in Android
                } else {
                    out.put(new JSONObject().put("type", type).put("path", copied(c.getLong(0))));
                }
            }
        } catch (IOException e) {
            Log.w(TAG, "phone messages: without its files", e);
        }
        m.text = text.toString();
        return out;
    }

    /** Copies a part to where iOS can read it, which deletes it; returns its path there. */
    private String copied(long part) throws IOException {
        String path = "/private/var/tmp/idroid-part-" + part;
        File f = new File(sync.home, "root" + path);
        try (InputStream in = app.getContentResolver().openInputStream(Uri.parse("content://mms/part/" + part))) {
            if (in == null) throw new IOException("no part " + part);
            Files.copy(in, f.toPath(), StandardCopyOption.REPLACE_EXISTING);
        }
        return path;
    }

    private void seen(JSONArray uuids) throws JSONException {
        Set<String> read = new HashSet<>();
        for (int i = 0; i < uuids.length(); i++) read.add(uuids.getString(i));
        ContentValues v = new ContentValues();
        v.put("read", 1);
        v.put("seen", 1);
        for (Map.Entry<String, Known> e : known.entrySet()) {
            if (e.getValue().read || !read.contains(e.getValue().uuid)) continue;
            e.getValue().read = true;
            String[] key = e.getKey().split(":");
            try {
                app.getContentResolver().update(Uri.parse("content://" + key[0]), v, "_id=" + key[1], null);
            } catch (RuntimeException x) {
                Log.w(TAG, "phone messages: still unread in Android", x);  // only for the app that keeps them
            }
        }
        save();
    }

    private void send(JSONObject m) throws JSONException {
        Sending s = new Sending();
        s.id = m.getLong("id");
        s.since = SystemClock.elapsedRealtime();
        s.date = System.currentTimeMillis() - 2000;
        s.text = m.has("pdu") ? null : m.getString("text");
        try {
            if (m.has("pdu")) m.put("pdu", (s.pdu = forSending(new File(sync.home, "root/private/var/tmp/" + new File(m.getString("pdu")).getName()))).getPath());
            send(app, m);
            sending.add(s);
            sync.handler.postDelayed(tell, SENDING_MS + 1000);
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "phone messages: not sent", e);
            sent(s, false);
        }
    }

    /** Puts a multimedia message where Android's own part that sends it may read it (sender below). */
    private File forSending(File from) throws IOException {
        File dir = LogProvider.dir(app);
        dir.mkdirs();
        File to = new File(dir, from.getName());
        Files.move(from.toPath(), to.toPath(), StandardCopyOption.REPLACE_EXISTING);
        return to;
    }

    static final String SEND = "SEND";
    private static final int SHELL = 2000;

    /** The helper's process that sends one: as adb's shell, for Android sends for apps, and root is none. */
    static void sendAsShell(Context system) throws Exception {
        ByteArrayOutputStream b = new ByteArrayOutputStream();
        byte[] some = new byte[8192];
        for (int n; (n = System.in.read(some)) > 0; ) b.write(some, 0, n);
        JSONObject m = new JSONObject(b.toString("UTF-8"));
        String as = "com.android.shell";
        android.system.Os.setgid(SHELL);
        android.system.Os.setuid(SHELL);
        send(new ContextWrapper(system) {
            @Override
            public String getPackageName() {
                return as;
            }

            @Override
            public String getOpPackageName() {
                return as;
            }

            @Override
            public String getAttributionTag() {
                return null;
            }

            @Override
            public Context getApplicationContext() {
                return this;
            }
        }, m);
    }

    private static void send(Context c, JSONObject m) throws JSONException {
        SmsManager sms = manager(c);
        if (m.has("pdu")) {
            File pdu = new File(m.getString("pdu"));
            Uri uri = android.os.Process.myUid() != SHELL ? LogProvider.uri(pdu)
                    : new Uri.Builder().scheme("content").authority(c.getPackageName()).appendPath(pdu.getParentFile().getName()).appendPath(pdu.getName()).build();
            sms.sendMultimediaMessage(c, uri, null, null, null);
            return;
        }
        JSONArray to = m.getJSONArray("to");
        for (int i = 0; i < to.length(); i++)
            sms.sendMultipartTextMessage(to.getString(i), null, sms.divideMessage(m.getString("text")), null, null);
    }

    @SuppressWarnings("deprecation")  // the only way before Android 12
    private static SmsManager manager(Context c) {
        try {  // the one of a context, whose package Android asks about
            return (SmsManager) SmsManager.class.getMethod("getSmsManagerForContextAndSubscriptionId", Context.class, int.class)
                    .invoke(null, c, SmsManager.getDefaultSmsSubscriptionId());
        } catch (ReflectiveOperationException e) {
            return SmsManager.getDefault();
        }
    }

    private void sent(Sending s, boolean success) throws JSONException {
        sync.send(PhoneSync.message("message-sent").put("id", s.id).put("success", success));
    }

    /** Finds what became of those being sent: Android stores them, and with that says how it went. */
    private boolean settle(List<Message> all) throws JSONException {
        boolean changed = false;
        for (Iterator<Sending> i = sending.iterator(); i.hasNext(); ) {
            Sending s = i.next();
            Message its = null;
            for (Message m : all)
                if (m.mine && m.date >= s.date && !known.containsKey(m.key) && m.rich() == (s.text == null)
                        && (s.text == null || s.text.equals(m.text))) its = m;  // the oldest: the newest are first
            if (its != null) known.put(its.key, new Known(OURS + its.uuid(), true));
            boolean late = SystemClock.elapsedRealtime() - s.since > SENDING_MS;
            if (its == null && !late) continue;
            sent(s, its != null && !its.failed);
            if (s.pdu != null) s.pdu.delete();
            i.remove();
            changed = true;
        }
        return changed;
    }

    private void load() {
        try {
            JSONObject o = new JSONObject(new String(Files.readAllBytes(record.toPath()), StandardCharsets.UTF_8));
            for (Iterator<String> i = o.keys(); i.hasNext(); ) {
                String key = i.next(), state = o.getString(key);
                known.put(key, new Known(state.substring(1), state.charAt(0) == 'r'));
            }
        } catch (IOException | JSONException | RuntimeException e) {
            known.clear();  // the first time
        }
    }

    private void save() {
        File next = new File(record.getPath() + ".new");
        Map<String, String> states = new HashMap<>();
        for (Map.Entry<String, Known> e : known.entrySet()) states.put(e.getKey(), (e.getValue().read ? "r" : "u") + e.getValue().uuid);
        try {
            Files.write(next.toPath(), new JSONObject(states).toString().getBytes(StandardCharsets.UTF_8));
            Files.move(next.toPath(), record.toPath(), StandardCopyOption.REPLACE_EXISTING);
        } catch (IOException e) {
            Log.w(TAG, "phone messages", e);
        }
    }
}
