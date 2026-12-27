// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.Map;
import java.util.TreeMap;
import java.util.TreeSet;

/**
 * Keeps two folders the same, whichever of them changes. What both held after the last pass is
 * written down, which tells a file deleted in one from a file new in the other. A file changed
 * in both is kept twice. Nothing is deleted from one folder for being gone from the other when
 * most of the other is gone: that is a folder lost, not files deleted.
 */
class FolderMirror {
    /** How long a file must have been left alone before it is copied. */
    static final long QUIET_MS = 2000;
    private static final long KEEP_FREE = 1L << 30;
    private static final int LOST = 5;
    private static final String TEMPORARY = ".idroid-copy";

    /** The size (-1: a folder) and time of a file in each folder. */
    private static final class Entry {
        long size, time;

        static Entry of(File f) {
            Entry e = new Entry();
            e.size = f.isDirectory() ? -1 : f.length();
            e.time = f.isDirectory() ? 0 : f.lastModified();
            return e;
        }

        boolean same(long size, long time) {
            return this.size == size && this.time == time;
        }
    }

    private final File[] roots;
    private final File record;
    private final TreeSet<String> folders = new TreeSet<>();
    private boolean again;

    FolderMirror(File one, File other, File record) {
        roots = new File[] {one, other};
        this.record = record;
    }

    /** A file or folder was made at f in the folder with this index: give it its owner. */
    void made(int side, File f) throws IOException { }

    /** The file at f in the folder with this index is new, another or gone. */
    void changed(int side, File f) { }

    /** Whether an entry in either folder belongs to this mirror; skipped() is always excluded. */
    boolean included(String relativePath, String name, boolean directory) {
        return true;
    }

    /** The folders of both sides the last pass looked at. */
    TreeSet<String> folders() {
        return folders;
    }

    void note(String what, Exception e) { }

    /** Makes them the same; true when something was still being written, so to be called again. */
    boolean pass() throws IOException {
        again = false;
        folders.clear();
        Map<String, long[]> before = load();
        @SuppressWarnings({"unchecked", "rawtypes"}) Map<String, Entry>[] now = new Map[2];
        for (int i = 0; i < 2; i++) {
            now[i] = new TreeMap<>();
            list(roots[i], "", now[i]);
        }
        boolean[] lost = new boolean[2];
        for (int i = 0; i < 2; i++) {
            int gone = 0;
            for (String name : before.keySet()) if (!now[i].containsKey(name)) gone++;
            lost[i] = gone >= LOST && gone * 2 > before.size();
        }
        Map<String, long[]> after = new TreeMap<>();
        TreeSet<String> names = new TreeSet<>(before.keySet());
        names.addAll(now[0].keySet());
        names.addAll(now[1].keySet());
        // Backwards: what is in a folder goes before the folder does.
        for (String name : names.descendingSet()) {
            long[] old = before.get(name);
            try {
                if (gone(name, now, old, lost)) continue;
            } catch (IOException e) {
                note(name, e);
                if (old != null) after.put(name, old);
            }
        }
        for (String name : names) {
            Entry a = now[0].get(name), b = now[1].get(name);
            if (a == null && b == null || after.containsKey(name)) continue;
            try {
                keep(name, a, b, before.get(name));
                Entry x = Entry.of(new File(roots[0], name)), y = Entry.of(new File(roots[1], name));
                after.put(name, new long[] {x.size, x.time, y.size, y.time});
            } catch (Busy e) {
                again = true;
                if (before.get(name) != null) after.put(name, before.get(name));
            } catch (IOException e) {
                note(name, e);
                if (before.get(name) != null) after.put(name, before.get(name));
            }
        }
        if (!same(before, after)) save(after);
        return again;
    }

    private static final class Busy extends IOException { private static final long serialVersionUID = 1L; }

    /** Deletes what the other folder no longer has, if it is as it was; true if it is gone from both. */
    private boolean gone(String name, Map<String, Entry>[] now, long[] old, boolean[] lost) throws IOException {
        for (int i = 0; i < 2; i++) {
            Entry here = now[i].get(name);
            if (here == null || now[1 - i].containsKey(name) || old == null || lost[1 - i]) continue;
            if (!here.same(old[i * 2], old[i * 2 + 1])) return false;
            File f = new File(roots[i], name);
            String[] left = here.size < 0 ? f.list() : null;
            if (left != null && left.length > 0) return false;  // something else is in it
            Files.delete(f.toPath());
            changed(i, f);
            now[i].remove(name);
            return true;
        }
        return false;
    }

    private void keep(String name, Entry a, Entry b, long[] old) throws IOException {
        File x = new File(roots[0], name), y = new File(roots[1], name);
        if (a == null) copy(1, name, b);
        else if (b == null) copy(0, name, a);
        else if (a.size < 0 && b.size < 0) return;
        else if (old != null && a.same(old[0], old[1]) && b.same(old[2], old[3])) return;
        else if (old != null && a.same(old[0], old[1]) && a.size >= 0 && b.size >= 0) copy(1, name, b);
        else if (old != null && b.same(old[2], old[3]) && a.size >= 0 && b.size >= 0) copy(0, name, a);
        else if (a.size >= 0 && a.size == b.size && equal(x, y)) return;
        else {
            // The older one gets a name of its own and is copied in the next pass.
            int older = a.time <= b.time ? 0 : 1;
            File f = new File(roots[older], name);
            quiet(older == 0 ? a : b);
            quiet(older == 0 ? b : a);
            File other = free(f);
            Files.move(f.toPath(), other.toPath());
            changed(older, other);
            again = true;
            copy(1 - older, name, older == 0 ? b : a);
        }
    }

    private static File free(File f) {
        String name = f.getName();
        int dot = name.lastIndexOf('.');
        String stem = dot > 0 ? name.substring(0, dot) : name, end = dot > 0 ? name.substring(dot) : "";
        for (int i = 2; ; i++) {
            File other = new File(f.getParentFile(), stem + " " + i + end);
            if (!other.exists()) return other;
        }
    }

    private static void quiet(Entry e) throws IOException {
        long age = System.currentTimeMillis() - e.time;
        if (e.size >= 0 && age >= 0 && age < QUIET_MS) throw new Busy();
    }

    private void copy(int from, String name, Entry e) throws IOException {
        File source = new File(roots[from], name), target = new File(roots[1 - from], name);
        if (e.size < 0) {
            if (!target.mkdir() && !target.isDirectory()) throw new IOException("cannot make the folder");
            made(1 - from, target);
            return;
        }
        quiet(e);
        if (roots[1 - from].getUsableSpace() - e.size < KEEP_FREE) throw new IOException("not enough space");
        File temporary = new File(target.getParentFile(), TEMPORARY);
        try {
            try (InputStream in = new FileInputStream(source); FileOutputStream out = new FileOutputStream(temporary)) {
                byte[] b = new byte[1 << 18];
                for (int n; (n = in.read(b)) > 0; ) out.write(b, 0, n);
            }
            if (!e.same(source.length(), source.lastModified())) throw new Busy();
            made(1 - from, temporary);
            temporary.setLastModified(e.time);
            Files.move(temporary.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING);
            changed(1 - from, target);
        } finally {
            temporary.delete();
        }
    }

    private static boolean equal(File a, File b) throws IOException {
        try (InputStream x = new FileInputStream(a); InputStream y = new FileInputStream(b)) {
            byte[] p = new byte[1 << 16], q = new byte[1 << 16];
            while (true) {
                int n = fill(x, p), m = fill(y, q);
                if (n != m || !Arrays.equals(p, q)) return false;
                if (n < p.length) return true;
            }
        }
    }

    private static int fill(InputStream in, byte[] b) throws IOException {
        int at = 0;
        for (int n; at < b.length && (n = in.read(b, at, b.length - at)) > 0; ) at += n;
        return at;
    }

    /** Hidden files and unfinished downloads (Chrome's, Firefox's, Safari's) stay where they are. */
    static boolean skipped(String name) {
        return name.startsWith(".") || name.endsWith(".crdownload") || name.endsWith(".part") || name.endsWith(".download");
    }

    private void list(File folder, String prefix, Map<String, Entry> out) throws IOException {
        File[] files = folder.listFiles();
        if (files == null) throw new IOException("cannot list " + (prefix.isEmpty() ? "the folder" : prefix));
        folders.add(folder.getPath());
        for (File f : files) {
            if (skipped(f.getName())) continue;
            boolean folderToo = Files.isDirectory(f.toPath(), LinkOption.NOFOLLOW_LINKS);
            if (!folderToo && !Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS)) continue;
            String name = prefix + f.getName();
            if (!included(name, f.getName(), folderToo)) continue;
            out.put(name, Entry.of(f));
            if (folderToo) list(f, name + "/", out);
        }
    }

    private Map<String, long[]> load() {
        Map<String, long[]> out = new TreeMap<>();
        try (DataInputStream in = new DataInputStream(new java.io.BufferedInputStream(new FileInputStream(record)))) {
            for (int n = in.readInt(); n > 0; n--)
                out.put(in.readUTF(), new long[] {in.readLong(), in.readLong(), in.readLong(), in.readLong()});
        } catch (IOException e) {
            out.clear();  // the first pass: nothing is known to have been deleted
        }
        return out;
    }

    private void save(Map<String, long[]> entries) throws IOException {
        File next = new File(record.getPath() + ".new");
        try (DataOutputStream out = new DataOutputStream(new java.io.BufferedOutputStream(new FileOutputStream(next)))) {
            out.writeInt(entries.size());
            for (Map.Entry<String, long[]> e : entries.entrySet()) {
                out.writeUTF(e.getKey());
                for (long v : e.getValue()) out.writeLong(v);
            }
        }
        made(1, next);
        Files.move(next.toPath(), record.toPath(), StandardCopyOption.REPLACE_EXISTING);
    }

    private static boolean same(Map<String, long[]> a, Map<String, long[]> b) {
        if (!a.keySet().equals(b.keySet())) return false;
        for (String k : a.keySet()) if (!Arrays.equals(a.get(k), b.get(k))) return false;
        return true;
    }
}
