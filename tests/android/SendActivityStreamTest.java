// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * Verifies SendActivity.copyStream against a provider stream that returns no bytes without being
 * at its end (the condition #5126 fixed in AndroidFolder.streamFile): a zero-byte read must not
 * end the copy, or a file shared from Android into iOS is left short and the toast still counts
 * it as sent.
 */
public final class SendActivityStreamTest {
    /** The reads a stream hands out, in order: an Integer is that read's count, a byte[] its data. */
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

    private static byte[] copy(InputStream source) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        SendActivity.copyStream(source, out);
        return out.toByteArray();
    }

    private static void check(boolean ok, String label) {
        if (!ok) throw new AssertionError(label);
        System.out.println("PASS " + label);
    }

    public static void main(String[] args) throws Exception {
        byte[] part1 = "hello ".getBytes(StandardCharsets.UTF_8);
        byte[] part2 = "world".getBytes(StandardCharsets.UTF_8);
        byte[] expected = "hello world".getBytes(StandardCharsets.UTF_8);

        byte[] mid = copy(new ScriptedInputStream(part1, 0, part2));
        check(Arrays.equals(mid, expected),
                "zero-byte read mid-stream does not truncate the file (got " + mid.length + " bytes)");

        byte[] lead = copy(new ScriptedInputStream(0, 0, expected));
        check(Arrays.equals(lead, expected),
                "leading zero-byte reads do not truncate the file (got " + lead.length + " bytes)");

        byte[] tail = copy(new ScriptedInputStream(part1, 0));
        check(Arrays.equals(tail, part1),
                "a zero-byte read after the last data keeps it (got " + tail.length + " bytes)");

        byte[] empty = copy(new ScriptedInputStream(0));
        check(empty.length == 0, "an empty stream that reads zero copies nothing");

        // The bound FolderStream.write keeps: fifteen empty reads are tolerated, the sixteenth
        // ends the copy instead of holding the thread on a provider that never answers.
        Object[] fifteen = new Object[16];
        Arrays.fill(fifteen, 0);
        fifteen[15] = expected;
        check(Arrays.equals(copy(new ScriptedInputStream(fifteen)), expected),
                "fifteen empty reads in a row still copy the file");

        Object[] sixteen = new Object[16];
        Arrays.fill(sixteen, 0);
        try {
            copy(new ScriptedInputStream(sixteen));
            throw new AssertionError("sixteen empty reads in a row must end the copy");
        } catch (IOException ended) {
            check(ended.getMessage() != null && ended.getMessage().contains("No progress"),
                    "sixteen empty reads in a row end the copy");
        }
    }
}
