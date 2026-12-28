// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Verifies FolderStream.write against a frame reader matching guest/share/FolderLink.m
 * (where a 0-length frame terminates the transfer). Exercises real TCP framing on both host JVM
 * and Android ART (app_process).
 */
public final class AndroidFolderStreamTest {
    private static final class ScriptedInputStream extends InputStream {
        private final Object[] steps;
        private int index;

        ScriptedInputStream(Object... steps) {
            this.steps = steps;
        }

        @Override public int read() {
            throw new UnsupportedOperationException();
        }

        @Override public int read(byte[] b, int off, int len) {
            if (index >= steps.length) return -1;
            Object step = steps[index++];
            if (step instanceof Integer) return (Integer) step;
            byte[] chunk = (byte[]) step;
            if (chunk.length > len) throw new IllegalStateException("chunk too large");
            System.arraycopy(chunk, 0, b, off, chunk.length);
            return chunk.length;
        }
    }

    // Mirrors guest/share/FolderLink.m lines 62-71: size == 0 is the EOF sentinel.
    private static byte[] readFramed(DataInputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buffer = new byte[65536];
        for (;;) {
            int size = in.readInt();
            if (size == 0) break;
            if (size < 0 || size > buffer.length) throw new IOException("bad frame size: " + size);
            in.readFully(buffer, 0, size);
            out.write(buffer, 0, size);
        }
        return out.toByteArray();
    }

    private static byte[] transferOverLoopback(InputStream source) throws Exception {
        InetAddress loopback = InetAddress.getLoopbackAddress();
        try (ServerSocket server = new ServerSocket(0, 1, loopback)) {
            AtomicReference<Throwable> writerError = new AtomicReference<>();
            Thread writer = new Thread(() -> {
                try (Socket s = server.accept();
                     DataOutputStream out = new DataOutputStream(s.getOutputStream())) {
                    FolderStream.write(source, out, () -> true);
                    out.flush();
                } catch (Throwable t) {
                    writerError.set(t);
                }
            }, "folder-stream-test-writer");
            writer.start();
            try (Socket client = new Socket(loopback, server.getLocalPort());
                 DataInputStream in = new DataInputStream(client.getInputStream())) {
                byte[] received = readFramed(in);
                writer.join(5000);
                if (writer.isAlive()) throw new AssertionError("writer did not finish");
                if (writerError.get() != null) throw new AssertionError(writerError.get());
                return received;
            }
        }
    }

    private static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError(label);
        System.out.println("PASS " + label);
    }

    public static void main(String[] args) throws Exception {
        byte[] part1 = "hello ".getBytes(StandardCharsets.UTF_8);
        byte[] part2 = "world".getBytes(StandardCharsets.UTF_8);
        byte[] expected = "hello world".getBytes(StandardCharsets.UTF_8);

        byte[] gotZeroMid = transferOverLoopback(new ScriptedInputStream(part1, 0, part2));
        check(Arrays.equals(gotZeroMid, expected),
                "zero-byte read mid-stream does not emit premature EOF (got " + gotZeroMid.length + " bytes)");

        byte[] gotZeroLead = transferOverLoopback(new ScriptedInputStream(0, 0, expected));
        check(Arrays.equals(gotZeroLead, expected),
                "leading zero-byte reads do not truncate file (got " + gotZeroLead.length + " bytes)");

        byte[] gotEmpty = transferOverLoopback(new ScriptedInputStream(0));
        check(gotEmpty.length == 0, "empty file with zero-byte read sends clean EOF");

        ByteArrayOutputStream revokedOut = new ByteArrayOutputStream();
        boolean revokedThrew = false;
        try {
            FolderStream.write(new ScriptedInputStream(0),
                    new DataOutputStream(revokedOut), () -> false);
        } catch (IOException e) {
            revokedThrew = "revoked".equals(e.getMessage());
        }
        check(revokedThrew && revokedOut.size() == 0,
                "revocation on zero-byte read aborts without emitting EOF frame");

        // A finite script keeps the test from hanging even if the retry bound is removed.
        Object[] stalled = new Object[1025];
        Arrays.fill(stalled, 0);
        stalled[0] = part1;
        ByteArrayOutputStream partial = new ByteArrayOutputStream();
        boolean failed = false;
        try {
            FolderStream.write(new ScriptedInputStream(stalled), new DataOutputStream(partial), () -> true);
        } catch (IOException e) {
            failed = true;
        }
        check(failed && partial.size() == 4 + part1.length,
                "a stalled provider aborts without committing a partial file");

        Object[] intermittent = new Object[128];
        for (int i = 0; i < intermittent.length; i++) intermittent[i] = i % 2 == 0 ? 0 : new byte[]{1};
        check(transferOverLoopback(new ScriptedInputStream(intermittent)).length == 64,
                "progress resets the zero-byte read count");

        int[] checks = {0};
        partial.reset();
        failed = false;
        try {
            FolderStream.write(new ScriptedInputStream(part1),
                    new DataOutputStream(partial), () -> ++checks[0] == 1);
        } catch (IOException e) {
            failed = "revoked".equals(e.getMessage());
        }
        check(failed && partial.size() == 4 + part1.length,
                "revocation during the final read prevents the EOF frame");
    }
}
