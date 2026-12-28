// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.security.SecureRandom;

/**
 * crypt(3)'s SHA-512 method ({@code $6$}), written from its specification, "Unix crypt using
 * SHA-256 and SHA-512" (Ulrich Drepper). It is what the bootstrap's own {@code passwd} writes
 * and its PAM modules read; Android has no crypt(3).
 */
final class Sha512Crypt {
    static final String PREFIX = "$6$";
    private static final String ROUNDS = "rounds=";
    private static final int DEFAULT_ROUNDS = 5000, MIN_ROUNDS = 1000, MAX_ROUNDS = 999_999_999;
    // A hash in a file is the guest's to write: one that would take minutes is not tried.
    private static final int MAX_VERIFIED_ROUNDS = 200_000;
    private static final int SALT_LENGTH = 16;
    private static final String ALPHABET = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

    private Sha512Crypt() { }

    /** A new hash of the password, with a salt of its own. */
    static String hash(String password) {
        SecureRandom random = new SecureRandom();
        StringBuilder salt = new StringBuilder(SALT_LENGTH);
        for (int i = 0; i < SALT_LENGTH; i++) salt.append(ALPHABET.charAt(random.nextInt(ALPHABET.length())));
        return hash(password, PREFIX + salt);
    }

    /** Whether {@code hash} is one of this method's, and the password's. */
    static boolean verify(String password, String hash) {
        if (!hash.startsWith(PREFIX) || rounds(hash) > MAX_VERIFIED_ROUNDS) return false;
        return MessageDigest.isEqual(hash(password, hash).getBytes(StandardCharsets.UTF_8),
                hash.getBytes(StandardCharsets.UTF_8));
    }

    private static int rounds(String setting) {
        if (!setting.startsWith(ROUNDS, PREFIX.length())) return DEFAULT_ROUNDS;
        int from = PREFIX.length() + ROUNDS.length(), end = setting.indexOf('$', from);
        try {
            long n = Long.parseLong(setting.substring(from, end < 0 ? setting.length() : end));
            return (int) Math.max(MIN_ROUNDS, Math.min(MAX_ROUNDS, n));
        } catch (NumberFormatException e) {
            return MAX_ROUNDS;  // not a setting crypt(3) takes
        }
    }

    /** crypt(password, setting): the setting is {@code $6$[rounds=N$]salt}, or a whole hash. */
    static String hash(String password, String setting) {
        int rounds = rounds(setting);
        boolean explicit = setting.startsWith(ROUNDS, PREFIX.length());
        int from = explicit ? setting.indexOf('$', PREFIX.length()) + 1 : PREFIX.length();
        int end = setting.indexOf('$', from);
        String saltText = setting.substring(from, end < 0 ? setting.length() : end);
        if (saltText.length() > SALT_LENGTH) saltText = saltText.substring(0, SALT_LENGTH);
        byte[] key = password.getBytes(StandardCharsets.UTF_8);
        byte[] salt = saltText.getBytes(StandardCharsets.UTF_8);
        MessageDigest sha = sha512();

        sha.update(key);
        sha.update(salt);
        sha.update(key);
        byte[] b = sha.digest();

        sha.update(key);
        sha.update(salt);
        sha.update(repeated(b, key.length));
        for (int n = key.length; n > 0; n >>= 1) sha.update((n & 1) != 0 ? b : key);
        byte[] a = sha.digest();

        for (int i = 0; i < key.length; i++) sha.update(key);
        byte[] p = repeated(sha.digest(), key.length);
        for (int i = 0; i < 16 + (a[0] & 0xff); i++) sha.update(salt);
        byte[] s = repeated(sha.digest(), salt.length);

        for (int i = 0; i < rounds; i++) {
            sha.update((i & 1) != 0 ? p : a);
            if (i % 3 != 0) sha.update(s);
            if (i % 7 != 0) sha.update(p);
            sha.update((i & 1) != 0 ? a : p);
            a = sha.digest();
        }

        StringBuilder out = new StringBuilder(PREFIX);
        if (explicit) out.append(ROUNDS).append(rounds).append('$');
        out.append(saltText).append('$');
        // The digest in groups of three bytes, 21 apart, each group beginning one place on.
        for (int i = 0, x = 0, y = 21, z = 42; i < 21; i++) {
            append(out, a[x], a[y], a[z], 4);
            int first = x;
            x = y + 1;
            y = z + 1;
            z = first + 1;
        }
        append(out, (byte) 0, (byte) 0, a[63], 2);
        return out.toString();
    }

    private static void append(StringBuilder out, byte high, byte middle, byte low, int digits) {
        int v = (high & 0xff) << 16 | (middle & 0xff) << 8 | low & 0xff;
        for (int i = 0; i < digits; i++, v >>= 6) out.append(ALPHABET.charAt(v & 63));
    }

    private static byte[] repeated(byte[] digest, int length) {
        byte[] out = new byte[length];
        for (int i = 0; i < length; i++) out[i] = digest[i % digest.length];
        return out;
    }

    private static MessageDigest sha512() {
        try {
            return MessageDigest.getInstance("SHA-512");
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);  // every Android has it
        }
    }
}
