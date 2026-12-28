// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.concurrent.CyclicBarrier;
import java.util.concurrent.TimeUnit;

/** A file sent to iOS has its own name only when all of it is there. */
public final class SendActivityTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    private static String names(File dir) {
        String[] all = dir.list();
        Arrays.sort(all);
        return String.join("|", all);
    }

    /** `size` bytes, and then `end`. */
    private static InputStream stream(int size, Runnable end) {
        return new InputStream() {
            private int left = size;

            @Override public int read() { throw new UnsupportedOperationException(); }

            @Override public int read(byte[] b, int off, int len) throws IOException {
                if (left == 0) {
                    end.run();
                    throw new IOException("the sender went");
                }
                int n = Math.min(left, len);
                left -= n;
                return n;
            }
        };
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 2) {  // the child: this process ends in the middle of a copy
            SendActivity.receive(stream(200000, () -> Runtime.getRuntime().halt(9)), new File(args[0]), new File(args[1]), "video.mp4");
            return;
        }
        File parts = Files.createTempDirectory("parts").toFile(), dir = Files.createTempDirectory("send").toFile();
        Process child = new ProcessBuilder(System.getProperty("java.home") + "/bin/java", "-cp",
                System.getProperty("java.class.path"), SendActivityTest.class.getName(), parts.getPath(), dir.getPath())
                .inheritIO().start();
        check(child.waitFor() == 9, "the child ended in the copy");
        check(names(dir).isEmpty() && parts.list().length == 1, "the user's folder has " + names(dir));

        // The next send clears that away, into whatever folder it goes (its name is in the app's
        // language), and leaves alone what this process is writing and all that the user has.
        File other = Files.createTempDirectory("send").toFile();
        String own = ".send-12345678-1234-4234-8234-123456789abc";
        check(new File(other, own).createNewFile(), "a file of the user's");
        String left = parts.list()[0];
        InputStream second = stream(100000, () -> {
            SendActivity.discardParts(parts);
            check(parts.list().length == 1 && !parts.list()[0].equals(left), "the leftover goes, this copy stays: " + names(parts));
        });
        try {
            SendActivity.receive(second, parts, other, "video.mp4");
            throw new AssertionError("a broken stream is no file");
        } catch (IOException expected) { }
        check(names(other).equals(own) && names(parts).isEmpty(), "a failed copy left " + names(other) + ", " + names(parts));
        check(new File(other, own).delete() && other.delete(), "clean up");

        // The sender's stream ends well and then fails to close: not sent, so no file.
        try {
            SendActivity.receive(new ByteArrayInputStream(new byte[1000]) {
                @Override public void close() throws IOException { throw new IOException("close"); }
            }, parts, dir, "video.mp4");
            throw new AssertionError("a stream that did not close is no file");
        } catch (IOException expected) { }
        check(names(dir).isEmpty() && names(parts).isEmpty(), "a failed close left " + names(dir) + ", " + names(parts));

        byte[] data = new byte[150001];
        new java.util.Random(1).nextBytes(data);
        for (String name : new String[] {"a.b.txt", "a.b.txt", "plain", "plain"})
            check(Arrays.equals(data, Files.readAllBytes(
                    SendActivity.receive(new ByteArrayInputStream(data), parts, dir, name).toPath())), name);
        check(names(dir).equals("a.b (2).txt|a.b.txt|plain|plain (2)"), names(dir));
        for (File f : dir.listFiles()) f.delete();

        // Sends of one name whose streams end at the same moment: each has its file, whole.
        Thread[] sends = new Thread[16];
        CyclicBarrier end = new CyclicBarrier(sends.length);
        for (int i = 0; i < sends.length; i++) {
            byte[] mine = new byte[100000];
            Arrays.fill(mine, (byte) (i + 1));
            InputStream in = new ByteArrayInputStream(mine) {
                @Override public synchronized int read(byte[] b, int off, int len) {
                    int n = super.read(b, off, len);
                    try { if (n < 0) end.await(30, TimeUnit.SECONDS); }
                    catch (Exception e) { throw new AssertionError(e); }
                    return n;
                }
            };
            sends[i] = new Thread(() -> {
                try { SendActivity.receive(in, parts, dir, "same.bin"); }
                catch (IOException e) { throw new AssertionError(e); }
            });
        }
        for (Thread t : sends) t.start();
        for (Thread t : sends) t.join();
        check(dir.list().length == sends.length, "of " + sends.length + " sends there are " + names(dir));
        int sum = 0;
        for (File f : dir.listFiles()) {
            byte[] got = Files.readAllBytes(f.toPath());
            check(got.length == 100000, f + " is short");
            for (byte b : got) check(b == got[0], f + " is mixed");
            sum += got[0];
            f.delete();
        }
        check(sum == 16 * 17 / 2, "one send twice");
        check(dir.delete() && parts.delete(), "something is left");
        System.out.println("SendActivityTest passed");
    }
}
