// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.AtomicMoveNotSupportedException;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.nio.file.attribute.FileTime;
import java.nio.file.attribute.PosixFilePermissions;

/**
 * The passwords of the bootstrap's root and mobile accounts, which SSH and sudo ask for. They
 * are in its {@code etc/master.passwd}: RootHide's is made from the system's, where both are
 * {@value #DEFAULT_PASSWORD}, and rootless has Procursus's, where mobile's is and root has none.
 *
 * <p>They are read and written in the guest's files, so that iOS need not run. The bootstrap's
 * programs look accounts up in databases made from that file, which {@code idroid-daemon} makes
 * again when the file is the newer one: as it starts, and when it is asked to
 * ({@link DaemonClient#refreshAccounts}). Until then a change is {@link #pending}, and the
 * daemon does not start SSH with it (GuestBootstrapAccounts.swift).
 */
final class BootstrapAccounts {
    static final String DEFAULT_PASSWORD = "alpine";
    /** {@link #DEFAULT_PASSWORD} as iOS's own master.passwd has it, in crypt(3)'s first method. */
    private static final String SYSTEM_DEFAULT = "/smx7MYTQIi2M";
    private static final String[] DATABASES = {"pwd.db", "spwd.db"};
    private static final int FIELDS = 10;  // name:password:uid:gid:class:change:expire:gecos:home:shell

    /** Gives a new file the owner and mode iOS sees on the one it replaces. */
    interface Attributes {
        void copy(File from, File to) throws IOException;
    }

    private BootstrapAccounts() { }

    /** The installed bootstrap's master.passwd, or null: no bootstrap, or none of its packages yet. */
    static File file(File root) {
        DaemonClient.BootstrapInfo info = DaemonClient.readLocalBootstrap(root);
        if (info == null) return null;
        try {
            File file = new File(hostPath(root, info.jbroot), "etc/master.passwd");
            if (!Files.isRegularFile(file.toPath(), LinkOption.NOFOLLOW_LINKS)) return null;
            // A link on the way there is the guest's, and is not to lead out of its files.
            return RealPath.canonical(file).startsWith(RealPath.canonical(root) + File.separator) ? file : null;
        } catch (IOException e) {
            return null;
        }
    }

    /** The bootstrap's root on Android: {@code /var} is a link in iOS, and {@code /var/jb} may be. */
    private static File hostPath(File root, String jbroot) throws IOException {
        File jb = new File(root, jbroot.startsWith("/var/") ? "private" + jbroot : jbroot);
        if (!Files.isSymbolicLink(jb.toPath())) return jb;
        Path target = Files.readSymbolicLink(jb.toPath());
        return target.isAbsolute() ? new File(root, target.toString()) : new File(jb.getParentFile(), target.toString());
    }

    /** Whether root or mobile of the installed bootstrap still has the password everybody knows. */
    static boolean usesDefaultPassword(File root) {
        File file = file(root);
        if (file == null) return false;
        try {
            for (String line : read(file).split("\n", -1)) {
                String[] entry = entry(line);
                if (entry != null && isDefault(entry[1])) return true;
            }
        } catch (IOException e) {
            return false;
        }
        return false;
    }

    /** Whether master.passwd is not in the databases as it is: one is older, or was never made. */
    static boolean pending(File root) {
        File file = file(root);
        if (file == null) return false;
        try {
            FileTime written = Files.getLastModifiedTime(file.toPath());
            for (String name : DATABASES) {
                Path database = file.toPath().resolveSibling(name);
                if (Files.getLastModifiedTime(database, LinkOption.NOFOLLOW_LINKS).compareTo(written) < 0) return true;
            }
            return false;
        } catch (IOException e) {
            return true;  // missing, or not known to be as new
        }
    }

    /**
     * Sets the password of root and mobile, where the account has one: one that is locked
     * (rootless's root) stays so.
     */
    static void setPassword(File root, String password, Attributes attributes) throws IOException {
        File file = file(root);
        if (file == null) throw new IOException("the bootstrap has no master.passwd");
        String[] lines = read(file).split("\n", -1);
        boolean changed = false;
        for (int i = 0; i < lines.length; i++) {
            String[] entry = entry(lines[i]);
            if (entry == null || isLocked(entry[1])) continue;
            entry[1] = Sha512Crypt.hash(password);
            lines[i] = String.join(":", entry);
            changed = true;
        }
        if (!changed) throw new IOException("neither root nor mobile can sign in with a password");
        replace(file, String.join("\n", lines), attributes);
    }

    private static boolean isDefault(String hash) {
        return SYSTEM_DEFAULT.equals(hash) || Sha512Crypt.verify(DEFAULT_PASSWORD, hash);
    }

    private static boolean isLocked(String hash) {
        return hash.startsWith("*") || hash.startsWith("!");
    }

    /** The fields of root's or mobile's line, or null for any other. */
    private static String[] entry(String line) {
        if (!line.startsWith("root:") && !line.startsWith("mobile:")) return null;
        String[] fields = line.split(":", -1);
        return fields.length == FIELDS ? fields : null;
    }

    // One char a byte, so that what is not changed is written as it was read.
    private static String read(File file) throws IOException {
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.ISO_8859_1);
    }

    private static void replace(File file, String text, Attributes attributes) throws IOException {
        Path target = file.toPath();
        Path next = new File(file.getPath() + ".idroid-new").toPath();
        Files.deleteIfExists(next);
        try {
            // Never to be read by others, not even before it has its name.
            Files.createFile(next, PosixFilePermissions.asFileAttribute(PosixFilePermissions.fromString("rw-------")));
            Files.write(next, text.getBytes(StandardCharsets.ISO_8859_1), StandardOpenOption.WRITE);
            attributes.copy(file, next.toFile());
            // The daemon goes by which is newer, also after the phone's clock was set back: than the
            // databases, and than the file they may be being made from right now.
            long newest = Math.max(System.currentTimeMillis(), file.lastModified() + 1000);
            for (String database : DATABASES) {
                newest = Math.max(newest, new File(file.getParentFile(), database).lastModified() + 1000);
            }
            Files.setLastModifiedTime(next, FileTime.fromMillis(newest));
            // On the disk before it has the name: a phone that dies now is not to lose the accounts.
            try (FileChannel written = FileChannel.open(next, StandardOpenOption.WRITE)) {
                written.force(true);
            }
            try {
                Files.move(next, target, StandardCopyOption.ATOMIC_MOVE);
            } catch (AtomicMoveNotSupportedException e) {
                Files.move(next, target, StandardCopyOption.REPLACE_EXISTING);
            }
        } finally {
            Files.deleteIfExists(next);
        }
    }
}
