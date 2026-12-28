// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.ActivityNotFoundException;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.net.Uri;
import android.os.FileObserver;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.ArrayList;

/**
 * AirDrop in iOS's share sheet, sent by Android's Quick Share, which reaches AirDrop devices on
 * phones that support it. iOS's side (guest/airdrop/AirDrop.m) puts each share into a directory
 * "send-…" that it renames into place: the files, and links and text in ".text". This takes the
 * directory away and answers with an empty file beside it: "send-….opened" once Android has
 * opened Quick Share, "send-….failed" if nothing opens. A share goes as a whole or not at all.
 * Localized status texts from app/res/values*&#47;airdrop.xml are written to ".strings" in the
 * same directory so the guest window uses Android's string resources in the guest language.
 *
 * Its thread and the watch on that directory stay for as long as the app's process does.
 */
final class GuestAirDrop {
    private static final String TAG = "iDroid";
    private static final String QUICK_SHARE = "com.google.android.gms";
    private static final String QUICK_SHARE_ACTIVITY = "com.google.android.gms.nearby.sharing.main.MainActivity";
    private static final String STRINGS_FILE = ".strings";
    private static final long KEEP_MS = 60 * 60_000L;  // a transfer still reads its files after the sheet is gone
    private static final long ANSWER_MS = 60_000L;  // iOS waits for half of it
    /** Longer text goes as a file: an intent holds well under a megabyte, two bytes a character. */
    static final int MAX_TEXT = 64 * 1024;
    private static GuestAirDrop instance;

    private final Context context;
    private final File dir;
    private final Handler handler;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private FileObserver watch;
    private Object watched;  // the directory that watch looks at: a new system has its own

    private GuestAirDrop(Context c, File dir) {
        context = c;
        this.dir = dir;
        HandlerThread t = new HandlerThread("airdrop");
        t.start();
        handler = new Handler(t.getLooper());
    }

    /** With every boot of the iPhone, and whenever the panel finds it running. */
    static synchronized void start(Context c) {
        if (instance == null) {
            Context app = c.getApplicationContext();
            instance = new GuestAirDrop(app, new File(Device.PHONE.home(app),
                    "root/private/var/mobile/Library/Caches/dev.idroid.airdrop"));
            instance.handler.post(() -> FirmwareInstall.deleteTree(instance.dir));  // what an earlier run left
        }
        instance.handler.post(() -> {
            instance.watch();
            writeStrings(instance.context, instance.dir);
        });
    }

    /** Writes translated AirDrop UI strings (guest language) for guest/airdrop/AirDrop.m. */
    private static void writeStrings(Context c, File dir) {
        try {
            Context guest = guestContext(c);
            writeStrings(dir,
                    guest.getString(R.string.airdrop_looking),
                    guest.getString(R.string.airdrop_not_opened),
                    guest.getString(R.string.airdrop_cannot_send),
                    guest.getString(R.string.airdrop_partial));
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "cannot write AirDrop strings: " + e);
        }
    }

    private static Context guestContext(Context c) {
        Configuration config = new Configuration(c.getResources().getConfiguration());
        config.setLocales(AppLanguage.guestLocales(c));
        return c.createConfigurationContext(config);
    }

    static void writeStrings(File dir, String looking, String notOpened, String cannotSend, String partial)
            throws IOException {
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("no directory: " + dir);
        String body = "looking=" + oneLine(looking) + "\n"
                + "not_opened=" + oneLine(notOpened) + "\n"
                + "cannot_send=" + oneLine(cannotSend) + "\n"
                + "partial=" + oneLine(partial) + "\n";
        File target = new File(dir, STRINGS_FILE);
        File tmp = new File(dir, STRINGS_FILE + ".new");
        try (OutputStream out = new FileOutputStream(tmp)) {
            out.write(body.getBytes(StandardCharsets.UTF_8));
        }
        if (!tmp.renameTo(target)) {
            tmp.delete();
            throw new IOException("cannot replace " + target);
        }
    }

    private static String oneLine(String s) {
        if (s == null) return "";
        return s.replace('\r', ' ').replace('\n', ' ');
    }

    @SuppressWarnings("deprecation")  // FileObserver(File, int) is Android 10's
    private void watch() {
        if (watch != null && watched != null && watched.equals(key())) return;
        unwatch();
        if (!dir.isDirectory() && !dir.mkdirs()) {
            Log.w(TAG, "no directory for AirDrop");
            return;
        }
        watch = new FileObserver(dir.getPath(),
                FileObserver.MOVED_TO | FileObserver.DELETE_SELF | FileObserver.MOVE_SELF) {
            @Override
            public void onEvent(int event, String path) {
                if ((event & (FileObserver.DELETE_SELF | FileObserver.MOVE_SELF)) != 0)
                    handler.post(() -> gone(this));
                else if (path != null && path.startsWith("send-")) handler.post(() -> send(path));
            }
        };
        watch.startWatching();
        watched = key();
        String[] missed = dir.list();  // before the watch
        if (missed != null) for (String name : missed) if (name.startsWith("send-")) send(name);
    }

    /** The directory went, with its system: the next start watches the new one. */
    private void gone(FileObserver of) {
        if (watch == of) unwatch();
    }

    private void unwatch() {
        if (watch != null) watch.stopWatching();
        watch = null;
        watched = null;
    }

    private Object key() {
        try {
            return Files.readAttributes(dir.toPath(), BasicFileAttributes.class).fileKey();
        } catch (IOException e) {
            return null;
        }
    }

    private void send(String name) {
        File from = new File(dir, name);
        if (!from.isDirectory()) return;  // an answer, or a share that is taken already
        File[] answers = dir.listFiles();  // that iOS no longer waits for
        if (answers != null) for (File f : answers)
            if (f.isFile() && f.getName().startsWith("send-")
                    && System.currentTimeMillis() - f.lastModified() > ANSWER_MS) f.delete();
        File store = AirDropProvider.dir(context), share = new File(store, name);
        File[] old = store.listFiles();
        if (old != null) for (File f : old)
            if (System.currentTimeMillis() - f.lastModified() > KEEP_MS) FirmwareInstall.deleteTree(f);
        MainActivity panel = MainActivity.shown();
        if (panel == null || !store.isDirectory() && !store.mkdirs() || !from.renameTo(share)) {
            Log.w(TAG, "cannot take what AirDrop shares");
            FirmwareInstall.deleteTree(from);
            try {
                new File(dir, name + ".failed").createNewFile();
            } catch (IOException e) {  // iOS stops waiting by itself
                Log.w(TAG, "cannot answer AirDrop: " + e);
            }
            return;
        }
        try {
            Intent intent = intent(share);
            ui.post(() -> {
                boolean opened = open(panel, intent);
                handler.post(() -> answer(share, opened));
            });
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "AirDrop: " + e);
            answer(share, false);
        }
    }

    private void answer(File share, boolean opened) {
        if (!opened) FirmwareInstall.deleteTree(share);
        try {
            new File(dir, share.getName() + (opened ? ".opened" : ".failed")).createNewFile();
        } catch (IOException e) {  // iOS stops waiting by itself
            Log.w(TAG, "cannot answer AirDrop: " + e);
        }
    }

    /** What sends all of the share; throws if a part of it cannot be sent. */
    static Intent intent(File share) throws IOException {
        File text = new File(share, ".text");
        if (Files.isSymbolicLink(share.toPath()) || Files.isSymbolicLink(text.toPath()))
            throw new IOException("a symbolic link");
        if (text.length() > MAX_TEXT) {
            File file = new File(share, "Text.txt");
            for (int i = 2; file.exists(); i++) file = new File(share, "Text " + i + ".txt");
            if (!text.renameTo(file)) throw new IOException("cannot make a file of the text");
        }
        ArrayList<Uri> uris = new ArrayList<>();
        String type = null;
        File[] files = share.listFiles();
        if (files != null) for (File f : files) {
            if (f.equals(text)) continue;
            if (!f.isFile() || Files.isSymbolicLink(f.toPath()) || f.getName().startsWith("."))
                throw new IOException("not a file: " + f.getName());
            uris.add(AirDropProvider.uri(f));
            type = common(type, AirDropProvider.mime(f.getName()));
        }
        Intent intent = new Intent(uris.size() > 1 ? Intent.ACTION_SEND_MULTIPLE : Intent.ACTION_SEND);
        if (text.isFile())
            intent.putExtra(Intent.EXTRA_TEXT, new String(Files.readAllBytes(text.toPath()), StandardCharsets.UTF_8));
        if (uris.isEmpty()) {
            if (!text.isFile()) throw new IOException("nothing to send");
            return intent.setType("text/plain");
        }
        if (uris.size() > 1) intent.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
        else intent.putExtra(Intent.EXTRA_STREAM, uris.get(0));
        ClipData clip = ClipData.newRawUri(null, uris.get(0));
        for (int i = 1; i < uris.size(); i++) clip.addItem(new ClipData.Item(uris.get(i)));
        intent.setClipData(clip);
        return intent.setType(type).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
    }

    /** The type that takes in both: image/*, or any. */
    static String common(String a, String b) {
        if (a == null || a.equals(b)) return b;
        String major = a.substring(0, a.indexOf('/') + 1);
        return b.startsWith(major) ? major + "*" : "*/*";
    }

    /** Whether Android opened something to send it with. */
    private static boolean open(MainActivity panel, Intent intent) {
        // Android drops what an app opens from behind, and startActivity does not say so.
        if (!panel.onScreen() || panel.isFinishing() || panel.isDestroyed()) return false;
        try {
            try {
                // GMS now exposes multiple ACTION_SEND handlers (Quick Share, Wallet, Tap to Share),
                // so target Quick Share directly before falling back to the package or chooser.
                panel.startActivity(new Intent(intent).setClassName(QUICK_SHARE, QUICK_SHARE_ACTIVITY));
            } catch (ActivityNotFoundException | SecurityException e) {  // renamed activity
                try {
                    panel.startActivity(new Intent(intent).setPackage(QUICK_SHARE));
                } catch (ActivityNotFoundException | SecurityException e2) {  // a phone without Quick Share
                    panel.startActivity(Intent.createChooser(intent, null));
                }
            }
            return true;
        } catch (RuntimeException e) {  // nothing there for it, or too many files for one intent
            Log.w(TAG, "AirDrop: " + e);
            return false;
        }
    }
}
