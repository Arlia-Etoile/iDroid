// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.FileObserver;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;

/**
 * Host JVM test for AirDropProvider and GuestAirDrop using minimal Android stubs in
 * tests/host/airdrop-stubs/.
 */
public final class AirDropProviderTest {
    private static int failures;

    private static void check(String what, boolean ok) {
        if (ok) {
            System.out.println("ok   " + what);
        } else {
            System.err.println("FAIL " + what);
            failures++;
        }
    }

    private static void deleteRec(Path root) throws IOException {
        if (!Files.exists(root)) return;
        Files.walk(root).sorted(Comparator.reverseOrder()).forEach(p -> {
            try { Files.deleteIfExists(p); } catch (IOException ignored) {}
        });
    }

    private static boolean openRejected(AirDropProvider p, Uri uri, String mode) {
        try (ParcelFileDescriptor fd = p.openFile(uri, mode)) {
            return false;
        } catch (FileNotFoundException | SecurityException e) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    private static boolean openDeniedAsReadOnly(AirDropProvider p, Uri uri, String mode) {
        try (ParcelFileDescriptor fd = p.openFile(uri, mode)) {
            return false;
        } catch (SecurityException e) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    private static boolean openMissing(AirDropProvider p, Uri uri) {
        try (ParcelFileDescriptor fd = p.openFile(uri, "r")) {
            return false;
        } catch (FileNotFoundException e) {
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    private static boolean intentRejected(File share) {
        try {
            GuestAirDrop.intent(share);
            return false;
        } catch (IOException e) {
            return true;
        }
    }

    private static String repeat(String s, int count) {
        StringBuilder sb = new StringBuilder(s.length() * count);
        for (int i = 0; i < count; i++) sb.append(s);
        return sb.toString();
    }

    private static File makeShare(File dir, String name) throws IOException {
        File s = new File(dir, name);
        if (!s.mkdirs()) throw new IOException("mkdirs failed: " + s);
        return s;
    }

    private static void testIntentAndLimits(Path tmp, AirDropProvider provider) throws Exception {
        File store = tmp.resolve("intent-store").toFile();

        // Short text stays byte-for-byte intact (no trim of leading/trailing spaces or newlines).
        File wsShare = makeShare(store, "whitespace-text");
        String wsStr = "  line1\nline2\n  \n";
        Files.write(new File(wsShare, ".text").toPath(), wsStr.getBytes(StandardCharsets.UTF_8));
        Intent wsIntent = GuestAirDrop.intent(wsShare);
        check("short text preserves leading/trailing whitespace and newlines",
                wsStr.equals(wsIntent.getStringExtra(Intent.EXTRA_TEXT))
                        && wsIntent.getStream() == null);

        // Multiple texts joined with a single '\n' (AirDrop.m addText format): 65536 stays EXTRA_TEXT, 65537 -> file.
        File joinFit = makeShare(store, "join-fit");
        String joinFitStr = repeat("a", GuestAirDrop.MAX_TEXT - 2) + "\nb";
        byte[] joinFitBytes = joinFitStr.getBytes(StandardCharsets.UTF_8);
        check("joined text fit is exactly 65536 bytes", joinFitBytes.length == GuestAirDrop.MAX_TEXT);
        Files.write(new File(joinFit, ".text").toPath(), joinFitBytes);
        Intent joinFitIntent = GuestAirDrop.intent(joinFit);
        check("joined 65536-byte text stays EXTRA_TEXT verbatim",
                joinFitStr.equals(joinFitIntent.getStringExtra(Intent.EXTRA_TEXT))
                        && joinFitIntent.getStream() == null);

        File joinOver = makeShare(store, "join-over");
        String joinOverStr = repeat("a", GuestAirDrop.MAX_TEXT - 1) + "\nb";
        byte[] joinOverBytes = joinOverStr.getBytes(StandardCharsets.UTF_8);
        check("joined text over is exactly 65537 bytes", joinOverBytes.length == GuestAirDrop.MAX_TEXT + 1);
        Files.write(new File(joinOver, ".text").toPath(), joinOverBytes);
        Intent joinOverIntent = GuestAirDrop.intent(joinOver);
        check("joined 65537-byte text becomes Text.txt verbatim",
                joinOverIntent.getStringExtra(Intent.EXTRA_TEXT) == null
                        && joinOverIntent.getStream() != null
                        && Arrays.equals(joinOverBytes, Files.readAllBytes(new File(joinOver, "Text.txt").toPath())));

        // Text of exactly MAX_TEXT ASCII bytes stays EXTRA_TEXT.
        File exact = makeShare(store, "exact-ascii");
        String exactStr = repeat("a", GuestAirDrop.MAX_TEXT);
        Files.write(new File(exact, ".text").toPath(), exactStr.getBytes(StandardCharsets.UTF_8));
        Intent exactIntent = GuestAirDrop.intent(exact);
        check("exact MAX_TEXT stays EXTRA_TEXT",
                Intent.ACTION_SEND.equals(exactIntent.getAction())
                        && "text/plain".equals(exactIntent.getType())
                        && exactStr.equals(exactIntent.getStringExtra(Intent.EXTRA_TEXT))
                        && exactIntent.getStream() == null
                        && !new File(exact, "Text.txt").exists());

        // MAX_TEXT + 1 bytes becomes Text.txt served via AirDropProvider with exact content.
        File over = makeShare(store, "over-ascii");
        String overStr = exactStr + "b";
        byte[] overBytes = overStr.getBytes(StandardCharsets.UTF_8);
        Files.write(new File(over, ".text").toPath(), overBytes);
        Intent overIntent = GuestAirDrop.intent(over);
        File overFile = new File(over, "Text.txt");
        check("MAX_TEXT + 1 becomes Text.txt without EXTRA_TEXT",
                Intent.ACTION_SEND.equals(overIntent.getAction())
                        && "text/plain".equals(overIntent.getType())
                        && overIntent.getStringExtra(Intent.EXTRA_TEXT) == null
                        && overIntent.getStream() != null
                        && overIntent.getStream().toString().endsWith("/over-ascii/Text.txt")
                        && overFile.isFile()
                        && Arrays.equals(overBytes, Files.readAllBytes(overFile.toPath())));

        // Verify provider serves the generated Text.txt (relative to cache dir).
        File pOver = makeShare(AirDropProvider.dir(new Context(tmp.resolve("cache").toFile())), "send-text-1");
        Files.write(new File(pOver, ".text").toPath(), overBytes);
        Intent pOverIntent = GuestAirDrop.intent(pOver);
        try (ParcelFileDescriptor fd = provider.openFile(pOverIntent.getStream(), "r")) {
            check("provider serves generated Text.txt",
                    fd != null && Arrays.equals(overBytes, Files.readAllBytes(fd.getFile().toPath())));
        }

        // Umlauts: 'ä' is 2 bytes in UTF-8. MAX_TEXT/2 chars = MAX_TEXT bytes (EXTRA_TEXT); +1 byte => file.
        File umlautFit = makeShare(store, "umlaut-fit");
        String umlautStr = repeat("ä", GuestAirDrop.MAX_TEXT / 2);
        byte[] umlautBytes = umlautStr.getBytes(StandardCharsets.UTF_8);
        check("umlaut string is exactly MAX_TEXT UTF-8 bytes", umlautBytes.length == GuestAirDrop.MAX_TEXT);
        Files.write(new File(umlautFit, ".text").toPath(), umlautBytes);
        Intent umlautFitIntent = GuestAirDrop.intent(umlautFit);
        check("umlaut MAX_TEXT UTF-8 bytes stays EXTRA_TEXT",
                umlautStr.equals(umlautFitIntent.getStringExtra(Intent.EXTRA_TEXT))
                        && umlautFitIntent.getStream() == null);

        File umlautOver = makeShare(store, "umlaut-over");
        String umlautOverStr = umlautStr + "ö";
        byte[] umlautOverBytes = umlautOverStr.getBytes(StandardCharsets.UTF_8);
        Files.write(new File(umlautOver, ".text").toPath(), umlautOverBytes);
        Intent umlautOverIntent = GuestAirDrop.intent(umlautOver);
        File umlautFile = new File(umlautOver, "Text.txt");
        check("umlaut over MAX_TEXT UTF-8 bytes becomes Text.txt unchanged",
                umlautOverIntent.getStringExtra(Intent.EXTRA_TEXT) == null
                        && umlautOverIntent.getStream() != null
                        && Arrays.equals(umlautOverBytes, Files.readAllBytes(umlautFile.toPath())));

        // Existing Text.txt and Text 2.txt -> uses Text 3.txt without overwriting existing files.
        File collide = makeShare(store, "collide");
        Files.write(new File(collide, "Text.txt").toPath(), "keep1".getBytes(StandardCharsets.UTF_8));
        Files.write(new File(collide, "Text 2.txt").toPath(), "keep2".getBytes(StandardCharsets.UTF_8));
        Files.write(new File(collide, ".text").toPath(), overBytes);
        Intent collideIntent = GuestAirDrop.intent(collide);
        ArrayList<Uri> collideStreams = collideIntent.getStreams();
        check("existing Text.txt and Text 2.txt picks Text 3.txt",
                Intent.ACTION_SEND_MULTIPLE.equals(collideIntent.getAction())
                        && collideStreams != null && collideStreams.size() == 3
                        && "keep1".equals(new String(Files.readAllBytes(new File(collide, "Text.txt").toPath()), StandardCharsets.UTF_8))
                        && "keep2".equals(new String(Files.readAllBytes(new File(collide, "Text 2.txt").toPath()), StandardCharsets.UTF_8))
                        && Arrays.equals(overBytes, Files.readAllBytes(new File(collide, "Text 3.txt").toPath())));

        // Large text together with an image file -> SEND_MULTIPLE with common MIME type */*.
        File mixed = makeShare(store, "mixed");
        Files.write(new File(mixed, "pic.jpg").toPath(), new byte[] {1, 2, 3});
        Files.write(new File(mixed, ".text").toPath(), overBytes);
        Intent mixedIntent = GuestAirDrop.intent(mixed);
        ArrayList<Uri> mixedStreams = mixedIntent.getStreams();
        check("large text with image produces SEND_MULTIPLE and */*",
                Intent.ACTION_SEND_MULTIPLE.equals(mixedIntent.getAction())
                        && "*/*".equals(mixedIntent.getType())
                        && mixedIntent.getStringExtra(Intent.EXTRA_TEXT) == null
                        && mixedStreams != null && mixedStreams.size() == 2
                        && (mixedIntent.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0);

        // Invalid / incomplete shares must be rejected.
        File empty = makeShare(store, "empty");
        check("empty share rejected", intentRejected(empty));

        File withDir = makeShare(store, "with-dir");
        Files.write(new File(withDir, "ok.jpg").toPath(), new byte[] {1});
        if (!new File(withDir, "nested").mkdir()) throw new IOException("mkdir nested");
        check("share containing directory rejected", intentRejected(withDir));

        File outside = tmp.resolve("intent-outside.txt").toFile();
        Files.write(outside.toPath(), "secret".getBytes(StandardCharsets.UTF_8));
        File withLink = makeShare(store, "with-link");
        Files.write(new File(withLink, "ok.jpg").toPath(), new byte[] {1});
        Files.createSymbolicLink(new File(withLink, "link.txt").toPath(), outside.toPath());
        check("share containing symlink rejected", intentRejected(withLink));

        File textLink = makeShare(store, "text-link");
        Files.createSymbolicLink(new File(textLink, ".text").toPath(), outside.toPath());
        check("share with symlinked .text rejected", intentRejected(textLink));

        File shareLink = new File(store, "share-link");
        Files.createSymbolicLink(shareLink.toPath(), exact.toPath());
        check("symlinked share directory rejected", intentRejected(shareLink));

        File withHidden = makeShare(store, "with-hidden");
        Files.write(new File(withHidden, ".extra").toPath(), new byte[] {1});
        check("share with unknown hidden file rejected", intentRejected(withHidden));
    }

    private static void testStartFlowAndRewatch(Path tmp) throws Exception {
        File cache = tmp.resolve("flow-cache").toFile();
        Context ctx = new Context(cache);
        File airDir = new File(cache, "root/private/var/mobile/Library/Caches/dev.idroid.airdrop");
        File store = AirDropProvider.dir(ctx);
        FileObserver.CREATED.clear();

        // First start creates and starts one FileObserver.
        GuestAirDrop.start(ctx);
        check("start creates one observer", FileObserver.CREATED.size() == 1);
        FileObserver o1 = FileObserver.CREATED.get(0);
        check("first observer watching dir with DELETE_SELF and MOVE_SELF",
                o1.watching && o1.path.equals(airDir.getPath())
                        && (o1.mask & FileObserver.MOVED_TO) != 0
                        && (o1.mask & FileObserver.DELETE_SELF) != 0
                        && (o1.mask & FileObserver.MOVE_SELF) != 0);

        // Calling start again on the same directory does not replace the observer.
        GuestAirDrop.start(ctx);
        check("repeated start without change keeps single observer",
                FileObserver.CREATED.size() == 1 && o1.watching && o1.stops == 0);

        // .strings is written from Android string resources and survives stale-answer cleanup.
        File stringsFile = new File(airDir, ".strings");
        String stringsContent = stringsFile.isFile()
                ? new String(Files.readAllBytes(stringsFile.toPath()), StandardCharsets.UTF_8) : "";
        check("start writes .strings with all four keys",
                stringsContent.contains("looking=Looking for devices nearby…\n")
                        && stringsContent.contains("not_opened=Quick Share could not be opened.\n")
                        && stringsContent.contains("cannot_send=This content cannot be sent.\n")
                        && stringsContent.contains("partial=Part of this cannot be sent. Nothing was sent.\n"));
        File staleAnswer = new File(airDir, "send-stale.opened");
        Files.write(staleAnswer.toPath(), new byte[0]);
        long oldTime = System.currentTimeMillis() - 120_000L;
        staleAnswer.setLastModified(oldTime);
        stringsFile.setLastModified(oldTime);

        // 1) Success -> Quick Share intent opened -> .opened, cache kept.
        MainActivity panel = new MainActivity();
        MainActivity.current = panel;
        File s1 = makeShare(airDir, "send-ok");
        Files.write(new File(s1, "a.jpg").toPath(), new byte[] {9, 8});
        o1.onEvent(FileObserver.MOVED_TO, "send-ok");
        check("success writes .opened and starts Quick Share",
                new File(airDir, "send-ok.opened").isFile()
                        && !new File(airDir, "send-ok.failed").exists()
                        && panel.started.size() == 1
                        && "com.google.android.gms".equals(panel.started.get(0).getPackage())
                        && "com.google.android.gms.nearby.sharing.main.MainActivity"
                                .equals(panel.started.get(0).getClassName())
                        && !panel.started.get(0).isChooser()
                        && new File(store, "send-ok/a.jpg").isFile());
        check("stale answer cleanup removes old send-* file but keeps .strings",
                !staleAnswer.exists() && stringsFile.isFile());

        // writeStrings flattens CR/LF so translations stay one line per key.
        GuestAirDrop.writeStrings(airDir, "a\nb\rc", "x=y", "z", "p");
        String flat = new String(Files.readAllBytes(stringsFile.toPath()), StandardCharsets.UTF_8);
        check("writeStrings keeps one line per key and preserves '=' in value",
                "looking=a b c\nnot_opened=x=y\ncannot_send=z\npartial=p\n".equals(flat));

        // 2) No window -> .failed, cache cleaned.
        MainActivity.current = null;
        File s2 = makeShare(airDir, "send-nowin");
        Files.write(new File(s2, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-nowin");
        check("no window writes .failed and deletes cache",
                new File(airDir, "send-nowin.failed").isFile()
                        && !new File(airDir, "send-nowin").exists()
                        && !new File(store, "send-nowin").exists());

        // 2b) Window not in foreground (onScreen() == false) -> .failed, nothing opened, cache cleaned.
        MainActivity bg = new MainActivity();
        bg.onScreen = false;
        MainActivity.current = bg;
        File s2b = makeShare(airDir, "send-bg");
        Files.write(new File(s2b, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-bg");
        check("off-screen window writes .failed, opens nothing, deletes cache",
                new File(airDir, "send-bg.failed").isFile()
                        && bg.started.isEmpty()
                        && !new File(store, "send-bg").exists());

        // 3) Finishing window -> .failed, nothing opened, cache cleaned.
        MainActivity finishing = new MainActivity();
        finishing.finishing = true;
        MainActivity.current = finishing;
        File s3 = makeShare(airDir, "send-fin");
        Files.write(new File(s3, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-fin");
        check("finishing window writes .failed and deletes cache",
                new File(airDir, "send-fin.failed").isFile()
                        && finishing.started.isEmpty()
                        && !new File(store, "send-fin").exists());

        // 4) Destroyed window -> .failed, nothing opened, cache cleaned.
        MainActivity destroyed = new MainActivity();
        destroyed.destroyed = true;
        MainActivity.current = destroyed;
        File s4 = makeShare(airDir, "send-dest");
        Files.write(new File(s4, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-dest");
        check("destroyed window writes .failed and deletes cache",
                new File(airDir, "send-dest.failed").isFile()
                        && destroyed.started.isEmpty()
                        && !new File(store, "send-dest").exists());

        // 5) Arbitrary RuntimeException on Quick Share activity -> .failed, no crash.
        MainActivity boom = new MainActivity();
        boom.quickShareActivityError = new IllegalStateException("boom");
        boom.quickShareError = new IllegalStateException("pkg boom");
        boom.chooserError = new IllegalStateException("chooser boom");
        MainActivity.current = boom;
        File s5 = makeShare(airDir, "send-boom");
        Files.write(new File(s5, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-boom");
        check("RuntimeException writes .failed and deletes cache",
                new File(airDir, "send-boom.failed").isFile()
                        && boom.started.isEmpty()
                        && !new File(store, "send-boom").exists());

        // 5b) Renamed Quick Share activity -> falls back to setPackage(QUICK_SHARE) -> .opened.
        MainActivity renamed = new MainActivity();
        renamed.quickShareActivityError = new ActivityNotFoundException();
        MainActivity.current = renamed;
        File s5b = makeShare(airDir, "send-renamed");
        Files.write(new File(s5b, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-renamed");
        check("missing Quick Share activity falls back to package and writes .opened",
                new File(airDir, "send-renamed.opened").isFile()
                        && renamed.started.size() == 1
                        && "com.google.android.gms".equals(renamed.started.get(0).getPackage())
                        && renamed.started.get(0).getClassName() == null
                        && !renamed.started.get(0).isChooser());

        // 6) Without Quick Share (ActivityNotFoundException) -> Android chooser opens -> .opened.
        MainActivity noQs = new MainActivity();
        noQs.quickShareActivityError = new ActivityNotFoundException();
        noQs.quickShareError = new ActivityNotFoundException();
        MainActivity.current = noQs;
        File s6 = makeShare(airDir, "send-chooser");
        Files.write(new File(s6, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-chooser");
        check("ActivityNotFoundException falls back to chooser and writes .opened",
                new File(airDir, "send-chooser.opened").isFile()
                        && noQs.started.size() == 1
                        && noQs.started.get(0).isChooser());

        // 7) Chooser fails too -> .failed, cache cleaned.
        MainActivity noQsFail = new MainActivity();
        noQsFail.quickShareActivityError = new SecurityException("denied");
        noQsFail.quickShareError = new SecurityException("denied");
        noQsFail.chooserError = new ActivityNotFoundException();
        MainActivity.current = noQsFail;
        File s7 = makeShare(airDir, "send-chooser-fail");
        Files.write(new File(s7, "a.jpg").toPath(), new byte[] {1});
        o1.onEvent(FileObserver.MOVED_TO, "send-chooser-fail");
        check("failed chooser writes .failed and deletes cache",
                new File(airDir, "send-chooser-fail.failed").isFile()
                        && noQsFail.started.isEmpty()
                        && !new File(store, "send-chooser-fail").exists());

        // 8) Invalid share via start() (empty) -> .failed, nothing opened, cache cleaned.
        MainActivity badPanel = new MainActivity();
        MainActivity.current = badPanel;
        makeShare(airDir, "send-empty");
        o1.onEvent(FileObserver.MOVED_TO, "send-empty");
        check("empty share via start writes .failed and opens nothing",
                new File(airDir, "send-empty.failed").isFile()
                        && badPanel.started.isEmpty()
                        && !new File(store, "send-empty").exists());

        // 9) Directory deleted and recreated WITH DELETE_SELF event.
        o1.onEvent(FileObserver.DELETE_SELF, null);
        check("DELETE_SELF stops old observer", !o1.watching && o1.stops == 1);
        File movedOld1 = new File(cache, "old-dir-1");
        if (!airDir.renameTo(movedOld1)) throw new IOException("rename old dir 1 failed");
        if (!airDir.mkdirs()) throw new IOException("recreate dir 1 failed");
        GuestAirDrop.start(ctx);
        check("start after DELETE_SELF creates new observer", FileObserver.CREATED.size() == 2);
        FileObserver o2 = FileObserver.CREATED.get(1);
        check("new observer watching and old stopped", o2.watching && !o1.watching);

        // 10) Directory replaced WITHOUT DELETE_SELF, with a waiting share already inside.
        File movedOld2 = new File(cache, "old-dir-2");
        if (!airDir.renameTo(movedOld2)) throw new IOException("rename old dir 2 failed");
        if (!airDir.mkdirs()) throw new IOException("recreate dir 2 failed");
        MainActivity rewatchPanel = new MainActivity();
        MainActivity.current = rewatchPanel;
        File waiting = makeShare(airDir, "send-waiting");
        Files.write(new File(waiting, "w.jpg").toPath(), new byte[] {4, 5});
        GuestAirDrop.start(ctx);
        check("start detects replaced dir without DELETE_SELF and stops o2",
                FileObserver.CREATED.size() == 3 && !o2.watching && o2.stops == 1);
        FileObserver o3 = FileObserver.CREATED.get(2);
        check("waiting share opened exactly once on rewatch",
                o3.watching && rewatchPanel.started.size() == 1
                        && new File(airDir, "send-waiting.opened").isFile());

        // 11) Late DELETE_SELF / MOVE_SELF from old observers must NOT stop o3.
        o1.onEvent(FileObserver.DELETE_SELF, null);
        o2.onEvent(FileObserver.DELETE_SELF, null);
        o2.onEvent(FileObserver.MOVE_SELF, null);
        check("late DELETE_SELF/MOVE_SELF from old observer leaves new observer watching",
                o3.watching && o3.stops == 0);

        // 12) MOVE_SELF on active observer stops it so next start creates o4.
        o3.onEvent(FileObserver.MOVE_SELF, null);
        check("MOVE_SELF stops active observer", !o3.watching && o3.stops == 1);
        GuestAirDrop.start(ctx);
        check("start after MOVE_SELF creates new observer",
                FileObserver.CREATED.size() == 4 && FileObserver.CREATED.get(3).watching);

        // 13) Failed take removes staged source so rewatch does not replay it,
        // and preserves any existing destination directory when renameTo fails.
        FileObserver o4 = FileObserver.CREATED.get(3);
        MainActivity.current = null;
        File sReplay = makeShare(airDir, "send-nowin-replay");
        Files.write(new File(sReplay, "a.jpg").toPath(), new byte[] {1});
        o4.onEvent(FileObserver.MOVED_TO, "send-nowin-replay");
        check("failed no-window take deletes staged source and writes .failed",
                new File(airDir, "send-nowin-replay.failed").isFile()
                        && !sReplay.exists()
                        && !new File(store, "send-nowin-replay").exists());
        o4.onEvent(FileObserver.DELETE_SELF, null);
        MainActivity replayPanel = new MainActivity();
        MainActivity.current = replayPanel;
        GuestAirDrop.start(ctx);
        FileObserver o5 = FileObserver.CREATED.get(4);
        check("rewatch does not replay previously failed share",
                o5.watching && replayPanel.started.isEmpty()
                        && !new File(airDir, "send-nowin-replay.opened").exists());

        File existing = makeShare(store, "send-collide");
        File keep = new File(existing, "keep.jpg");
        Files.write(keep.toPath(), "keep".getBytes(StandardCharsets.UTF_8));
        File sCollide = makeShare(airDir, "send-collide");
        Files.write(new File(sCollide, "new.jpg").toPath(), "new".getBytes(StandardCharsets.UTF_8));
        MainActivity collidePanel = new MainActivity();
        MainActivity.current = collidePanel;
        o5.onEvent(FileObserver.MOVED_TO, "send-collide");
        check("renameTo failure removes source, writes .failed, and preserves existing destination",
                new File(airDir, "send-collide.failed").isFile()
                        && !sCollide.exists()
                        && collidePanel.started.isEmpty()
                        && keep.isFile()
                        && "keep".equals(new String(Files.readAllBytes(keep.toPath()), StandardCharsets.UTF_8)));

        File outsideDir = tmp.resolve("failed-outside-dir").toFile();
        if (!outsideDir.mkdirs()) throw new IOException("mkdir outsideDir");
        File outsideFile = new File(outsideDir, "safe.txt");
        Files.write(outsideFile.toPath(), "safe".getBytes(StandardCharsets.UTF_8));
        File symShare = new File(airDir, "send-sym-nowin");
        Files.createSymbolicLink(symShare.toPath(), outsideDir.toPath());
        MainActivity.current = null;
        o5.onEvent(FileObserver.MOVED_TO, "send-sym-nowin");
        check("failed symlink take removes only the symlink and keeps target intact",
                new File(airDir, "send-sym-nowin.failed").isFile()
                        && !Files.isSymbolicLink(symShare.toPath())
                        && !symShare.exists()
                        && outsideFile.isFile()
                        && "safe".equals(new String(Files.readAllBytes(outsideFile.toPath()), StandardCharsets.UTF_8)));

        deleteRec(store.toPath());
        Files.write(store.toPath(), "blocker".getBytes(StandardCharsets.UTF_8));
        try {
            File sStoreFile = makeShare(airDir, "send-storefile");
            Files.write(new File(sStoreFile, "x.jpg").toPath(), new byte[] {2});
            MainActivity.current = collidePanel;
            o5.onEvent(FileObserver.MOVED_TO, "send-storefile");
            check("mkdirs failure removes staged source, writes .failed, and keeps blocking file",
                    new File(airDir, "send-storefile.failed").isFile()
                            && !sStoreFile.exists()
                            && store.isFile()
                            && collidePanel.started.isEmpty());
        } finally {
            Files.deleteIfExists(store.toPath());
        }
    }

    public static void main(String[] args) throws Exception {
        Path tmp = Files.createTempDirectory("airdrop-provider-test-");
        try {
            File cache = tmp.resolve("cache").toFile();
            Context ctx = new Context(cache);
            File base = AirDropProvider.dir(ctx);
            File share = new File(base, "send-1-100-1");
            if (!share.mkdirs()) throw new IOException("mkdirs failed: " + share);

            byte[] photoBytes = "fake-jpeg-data".getBytes(StandardCharsets.UTF_8);
            File photo = new File(share, "Urlaubsgröße Bild.JPG");
            Files.write(photo.toPath(), photoBytes);

            File hidden = new File(share, ".text");
            Files.write(hidden.toPath(), "secret".getBytes(StandardCharsets.UTF_8));

            File outside = tmp.resolve("outside.txt").toFile();
            Files.write(outside.toPath(), "outside".getBytes(StandardCharsets.UTF_8));

            File sub = new File(share, "sub");
            if (!sub.mkdirs()) throw new IOException("mkdirs sub failed");
            File nested = new File(sub, "deep.txt");
            Files.write(nested.toPath(), "deep".getBytes(StandardCharsets.UTF_8));

            File symlink = new File(share, "escape.txt");
            Files.createSymbolicLink(symlink.toPath(), outside.toPath());

            AirDropProvider p = new AirDropProvider();
            p.attachInfo(ctx);

            // Valid file with umlauts, spaces, and uppercase extension.
            Uri valid = AirDropProvider.uri(photo);
            check("uri uses content scheme and airdrop authority",
                    valid.toString().startsWith("content://dev.idroid.panel.airdrop/send-1-100-1/"));
            check("mime resolves case-insensitively", "image/jpeg".equals(p.getType(valid)));
            check("mime falls back to octet-stream",
                    "application/octet-stream".equals(AirDropProvider.mime("archive.unknownext")));
            check("mime handles file without extension",
                    "application/octet-stream".equals(AirDropProvider.mime("README")));
            check("mime handles trailing dot",
                    "application/octet-stream".equals(AirDropProvider.mime("photo.")));

            try (ParcelFileDescriptor fd = p.openFile(valid, "r")) {
                check("openFile read-only succeeds for valid file",
                        fd != null && fd.getFile().equals(photo));
            }
            Cursor c = p.query(valid, null, null, null, null);
            check("query returns 1 row with umlaut name and exact byte size",
                    c != null && c.getCount() == 1 && c.moveToFirst()
                            && photo.getName().equals(c.getString(c.getColumnIndex(OpenableColumns.DISPLAY_NAME)))
                            && c.getLong(c.getColumnIndex(OpenableColumns.SIZE)) == photoBytes.length);
            if (c != null) c.close();

            Cursor c2 = p.query(valid, new String[] {OpenableColumns.SIZE, "other"}, null, null, null);
            check("query honors explicit projection and fills unknown column with null",
                    c2 != null && c2.moveToFirst()
                            && c2.getLong(0) == photoBytes.length
                            && c2.isNull(1));
            if (c2 != null) c2.close();

            // Write modes must be rejected with SecurityException.
            for (String mode : new String[] {"w", "rw", "rwt", "wt", "wa", "r ", "", null}) {
                check("reject mode " + mode, openDeniedAsReadOnly(p, valid, mode));
            }

            // Invalid paths must be rejected by openFile and return null from query.
            String auth = "content://dev.idroid.panel.airdrop";
            String[] badUris = {
                auth,
                auth + "/send-1-100-1",
                auth + "/send-1-100-1/sub/deep.txt",
                auth + "/send-1-100-1/..",
                auth + "/send-1-100-1/%2e%2e",
                auth + "/../outside.txt",
                auth + "/%2e%2e/outside.txt",
                auth + "/send-1-100-1/.text",
                auth + "/.hidden/file.txt",
                auth + "/send-1-100-1/a%2Fb",
                auth + "/send-1-100-1/",
                auth + "/send-1-100-1/missing.txt",
            };
            for (String raw : badUris) {
                Uri u = Uri.parse(raw);
                check("openFile rejects " + raw, openMissing(p, u));
                check("query returns null for " + raw, p.query(u, null, null, null, null) == null);
            }

            // Directory itself is not a file.
            check("openFile rejects directory", openRejected(p, Uri.parse(auth + "/send-1-100-1/sub"), "r"));

            // Symlink escaping cache/airdrop must be rejected by both openFile and query.
            Uri symUri = AirDropProvider.uri(symlink);
            check("openFile rejects symlink escape", openMissing(p, symUri));
            check("query returns null for symlink escape", p.query(symUri, null, null, null, null) == null);

            // Mutating ContentProvider methods must fail.
            boolean insertThrew = false, deleteThrew = false, updateThrew = false;
            try { p.insert(valid, null); } catch (UnsupportedOperationException e) { insertThrew = true; }
            try { p.delete(valid, null, null); } catch (UnsupportedOperationException e) { deleteThrew = true; }
            try { p.update(valid, null, null, null); } catch (UnsupportedOperationException e) { updateThrew = true; }
            check("insert/delete/update throw UnsupportedOperationException",
                    insertThrew && deleteThrew && updateThrew);

            // GuestAirDrop.common() combines MIME types.
            check("common(null, image/jpeg) == image/jpeg",
                    "image/jpeg".equals(GuestAirDrop.common(null, "image/jpeg")));
            check("common(image/jpeg, image/jpeg) == image/jpeg",
                    "image/jpeg".equals(GuestAirDrop.common("image/jpeg", "image/jpeg")));
            check("common(image/jpeg, image/png) == image/*",
                    "image/*".equals(GuestAirDrop.common("image/jpeg", "image/png")));
            check("common(image/*, image/heic) == image/*",
                    "image/*".equals(GuestAirDrop.common("image/*", "image/heic")));
            check("common(video/mp4, video/quicktime) == video/*",
                    "video/*".equals(GuestAirDrop.common("video/mp4", "video/quicktime")));
            check("common(image/jpeg, video/mp4) == */*",
                    "*/*".equals(GuestAirDrop.common("image/jpeg", "video/mp4")));
            check("common(image/*, application/pdf) == */*",
                    "*/*".equals(GuestAirDrop.common("image/*", "application/pdf")));
            check("common(*/*, image/jpeg) == */*",
                    "*/*".equals(GuestAirDrop.common("*/*", "image/jpeg")));

            testIntentAndLimits(tmp, p);
            testStartFlowAndRewatch(tmp);

            if (failures > 0) {
                System.err.println(failures + " checks failed");
                System.exit(1);
            }
            System.out.println("AirDropProviderTest: ok");
        } finally {
            deleteRec(tmp);
        }
    }
}
