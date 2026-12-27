// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.file.Files;
import java.util.Arrays;

public final class FolderMirrorTest {
    private static File top, a, b;

    private static void put(File f, String text, long age) throws IOException {
        f.getParentFile().mkdirs();
        Files.write(f.toPath(), text.getBytes("UTF-8"));
        f.setLastModified(System.currentTimeMillis() - age * 1000);
    }

    private static boolean pass() throws IOException {
        return new FolderMirror(a, b, new File(top, "record")) {
            @Override
            void note(String what, Exception e) {
                throw new AssertionError(what, e);
            }
        }.pass();
    }

    private static void check(String name, String one, String other) throws IOException {
        for (File root : new File[] {a, b}) {
            File f = new File(root, name);
            String want = root == a ? one : other, got = !f.exists() ? null : f.isDirectory() ? "/" : new String(Files.readAllBytes(f.toPath()), "UTF-8");
            if (want == null ? got != null : !want.equals(got)) throw new AssertionError(f + ": " + got + ", not " + want);
        }
    }

    private static void both(String name, String text) throws IOException {
        check(name, text, text);
    }

    public static void main(String[] args) throws IOException {
        top = Files.createTempDirectory("mirror").toFile();
        a = new File(top, "a");
        b = new File(top, "b");
        a.mkdir();
        b.mkdir();
        put(new File(a, "x.txt"), "x", 100);
        put(new File(b, "d/y.txt"), "y", 100);
        put(new File(a, "same"), "same", 100);
        put(new File(b, "same"), "same", 50);
        put(new File(a, "c.txt"), "old", 100);
        put(new File(b, "c.txt"), "new", 50);
        put(new File(a, "z.crdownload"), "z", 100);
        put(new File(a, "now"), "n", 0);
        if (!pass()) throw new AssertionError("a file being written needs another pass");
        both("x.txt", "x");
        both("d/y.txt", "y");
        both("same", "same");
        both("c.txt", "new");
        check("z.crdownload", "z", null);
        check("now", "n", null);
        put(new File(a, "now"), "n", 10);
        pass();
        both("now", "n");
        both("c 2.txt", "old");
        put(new File(b, "x.txt"), "x2", 20);
        new File(a, "same").delete();
        new File(b, "d/y.txt").delete();
        new File(b, "d").delete();
        if (pass()) throw new AssertionError("nothing is being written");
        both("x.txt", "x2");
        both("same", null);
        both("d", null);
        // Changed in one and deleted in the other: the change stays.
        put(new File(a, "now"), "n3", 5);
        new File(b, "now").delete();
        pass();
        both("now", "n3");
        // A folder deleted while a file came into it on the other side.
        put(new File(a, "e/1"), "1", 100);
        pass();
        new File(b, "e/1").delete();
        new File(b, "e").delete();
        put(new File(a, "e/2"), "2", 100);
        pass();
        both("e/1", null);
        both("e/2", "2");
        // Nearly all gone at once is no deletion.
        for (int i = 0; i < 9; i++) put(new File(a, "many" + i), "m", 100);
        pass();
        for (File f : b.listFiles()) if (f.isFile()) f.delete();
        pass();
        both("many3", "m");
        both("x.txt", "x2");
        for (File f : a.listFiles()) if (f.getName().startsWith(".")) throw new AssertionError("left " + f);
        // Filtered mirror: excluded files and folders (e.g., Voice Memos DB) are neither copied nor deleted.
        File fa = new File(top, "vm-a"), fb = new File(top, "vm-b");
        fa.mkdir();
        fb.mkdir();
        put(new File(fa, "memo1.m4a"), "audio1", 100);
        put(new File(fa, "notes.txt"), "ignore", 100);
        put(new File(fb, "CloudRecordings.db"), "db", 100);
        put(new File(fb, "CloudRecordings.db-wal"), "wal", 100);
        put(new File(fb, "ApplicationAssets/icon.png"), "asset", 100);
        put(new File(fb, "CaptureRecovery/part.m4a"), "part", 100);
        put(new File(fb, "ios_memo.m4a"), "audio2", 100);
        FolderMirror filtered = new FolderMirror(fa, fb, new File(top, "vm-record")) {
            @Override
            boolean included(String relativePath, String name, boolean directory) {
                return !directory && name.endsWith(".m4a");
            }

            @Override
            void note(String what, Exception e) {
                throw new AssertionError(what, e);
            }
        };
        filtered.pass();
        if (!new File(fb, "memo1.m4a").isFile()) throw new AssertionError("memo1.m4a not copied to iOS");
        if (!new File(fa, "ios_memo.m4a").isFile()) throw new AssertionError("ios_memo.m4a not copied to Android");
        if (new File(fb, "notes.txt").exists()) throw new AssertionError("notes.txt must not be copied");
        if (new File(fa, "CloudRecordings.db").exists()) throw new AssertionError("CloudRecordings.db must not be copied");
        if (new File(fa, "ApplicationAssets").exists()) throw new AssertionError("ApplicationAssets must not be copied");
        if (new File(fa, "CaptureRecovery").exists()) throw new AssertionError("CaptureRecovery must not be copied");
        if (!new File(fb, "CloudRecordings.db").isFile()) throw new AssertionError("CloudRecordings.db must stay intact");
        if (!new File(fb, "ApplicationAssets/icon.png").isFile()) throw new AssertionError("ApplicationAssets must stay intact");
        // Deleting memo1.m4a on Android removes only memo1.m4a on iOS, never internal DB files.
        new File(fa, "memo1.m4a").delete();
        filtered.pass();
        if (new File(fb, "memo1.m4a").exists()) throw new AssertionError("memo1.m4a deletion not propagated");
        if (!new File(fb, "CloudRecordings.db").isFile()) throw new AssertionError("CloudRecordings.db deleted on pass");
        if (!new File(fb, "ios_memo.m4a").isFile()) throw new AssertionError("ios_memo.m4a lost");

        System.out.println("FolderMirrorTest: ok");
    }
}
