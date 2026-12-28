// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.Set;
import java.util.UUID;

/**
 * "Send to iOS" in Android's share sheet, for files: they go to the "From Android" folder of
 * On My iPhone in iOS's Files app (IosFiles). Nothing of its own shows; a toast says what
 * happened. iOS need not be running: the Files app shows the files when it looks.
 */
public final class SendActivity extends Activity {
    @Override
    protected void attachBaseContext(android.content.Context base) {
        super.attachBaseContext(AppLanguage.wrap(base));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // Recreated (the manifest keeps it through rotation and resizing; this is for the rest):
        // the first instance's copy is still running, and the share is not taken twice.
        if (savedInstanceState != null) {
            finish();
            return;
        }
        if (Setup.needed(this)) {
            Toast.makeText(this, R.string.ipa_no_ios, Toast.LENGTH_LONG).show();
            finish();
            return;
        }
        Intent intent = getIntent();
        ArrayList<Uri> files = SharedFiles.files(intent);
        if (files.isEmpty()) {
            finish();
            return;
        }
        Device device = Device.current(this);
        File storage = IosFiles.localStorage(this, device);
        if (storage == null) {
            Toast.makeText(this, R.string.send_no_files_app, Toast.LENGTH_LONG).show();
            finish();
            return;
        }
        // Read while this activity lives: the permission to read the files is its.
        Handler main = new Handler(Looper.getMainLooper());
        new Thread(() -> {
            File dir = new File(storage, getString(R.string.send_folder));
            dir.mkdirs();
            IosFiles.shared(dir);
            File parts = new File(device.home(this), PARTS);
            parts.mkdirs();
            discardParts(parts);
            int done = 0;
            for (Uri u : files) if (copy(u, parts, dir)) done++;
            int n = done;
            main.post(() -> {
                Toast.makeText(this, getResources().getQuantityString(R.plurals.send_files_done, n, n, files.size()),
                        Toast.LENGTH_LONG).show();
                finish();
            });
        }, "send").start();
    }

    private boolean copy(Uri u, File parts, File dir) {
        String name = Installer.displayName(this, u);
        if (name == null || name.isEmpty()) name = u.getLastPathSegment();
        if (name == null || name.isEmpty()) name = "file";
        name = name.replace('/', '_');
        if (name.startsWith(".")) name = "_" + name;
        try {
            InputStream in = getContentResolver().openInputStream(u);
            if (in == null) throw new IOException("no stream");
            receive(in, parts, dir, name);
            return true;
        } catch (IOException | SecurityException e) {
            return false;
        }
    }

    /**
     * Where files are until they are whole: beside the device's root, so that neither iOS nor
     * IosFiles shows them, and on its file system, so that a rename takes them in. Kernel.deleteSystem
     * takes it away with the root.
     */
    static final String PARTS = "sending";
    /** Consecutive reads of no bytes tolerated before the copy gives up (FolderStream's bound). */
    static final int MAX_EMPTY_READS = 16;
    private static final Set<String> writing = new HashSet<>();

    /**
     * The stream's file in `dir`, there only once it is whole and the stream closed without an
     * error: while iOS is off nothing keeps this process after the user has left, so Android can
     * end it half way, and a short file would look like the one that was shared. Closes the stream.
     */
    static File receive(InputStream stream, File parts, File dir, String name) throws IOException {
        File part = new File(parts, UUID.randomUUID().toString());
        synchronized (writing) { writing.add(part.getName()); }
        try {
            try (InputStream in = stream; OutputStream out = new FileOutputStream(part)) {
                copyStream(in, out);
            }
            IosFiles.shared(part);
            synchronized (writing) {
                File f = new File(dir, name);
                for (int k = 2; f.exists(); k++) {
                    int dot = name.lastIndexOf('.');
                    f = new File(dir, (dot > 0 ? name.substring(0, dot) : name) + " (" + k + ")" + (dot > 0 ? name.substring(dot) : ""));
                }
                if (!part.renameTo(f)) throw new IOException("cannot rename " + part);
                return f;
            }
        } finally {
            part.delete();
            synchronized (writing) { writing.remove(part.getName()); }
        }
    }

    /** What an earlier process was ended in the middle of; not another send's of this one. */
    static void discardParts(File parts) {
        String[] names = parts.list();
        if (names == null) return;
        synchronized (writing) {
            for (String n : names) if (!writing.contains(n)) new File(parts, n).delete();
        }
    }

    /**
     * What the stream holds, to the file. A provider's stream can return no bytes without being
     * at its end, and ending the copy on one leaves a short file that the toast counts as sent
     * (AndroidFolder.streamFile, #5126).
     */
    static void copyStream(InputStream in, OutputStream out) throws IOException {
        byte[] buf = new byte[1 << 16];
        int emptyReads = 0;
        for (int n; (n = in.read(buf)) != -1; ) {
            if (n == 0) {
                // As FolderStream.write bounds it: a provider that never returns data would
                // hold this thread for good, and the part file is dropped either way.
                if (++emptyReads >= MAX_EMPTY_READS) throw new IOException("No progress reading shared file");
                continue;
            }
            emptyReads = 0;
            out.write(buf, 0, n);
        }
    }
}
