// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.attribute.PosixFilePermissions;
import java.util.ArrayList;
import java.util.List;

public final class BootstrapAccountsTest {
    private static final String ROOTHIDE = "/private/var/containers/Bundle/Application/.jbroot-000114514191980C";
    // alpine, in the first method of crypt(3) and in SHA-512 (openssl passwd -6 -salt abcdefghijklmnop alpine).
    private static final String DES_ALPINE = "/smx7MYTQIi2M";
    private static final String SHA_ALPINE = "$6$abcdefghijklmnop$D/KvH2YwRwA7bdfhgPGNXLnWwnnkIeakFb4ZCOp8iwdYFWEw"
            + ".ktwhRzDF26bpHA5r7LARGTtZBkxD9/LYYS.i1";

    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static String accounts(String rootHash, String mobileHash) {
        return "##\n# User Database\n##\n"
                + "nobody:*:-2:-2::0:0:Unprivileged User:/var/empty:/usr/bin/false\n"
                + "root:" + rootHash + ":0:0::0:0:System Administrator:/var/root:/usr/bin/zsh\n"
                + "mobile:" + mobileHash + ":501:501::0:0:Mobile User:/var/mobile:/usr/bin/zsh\n"
                + "_apt:*:1001:4294967295::0:0:User &:/var/empty:/usr/sbin/nologin\n";
    }

    /** A guest root with a bootstrap's record and its accounts (null: no packages yet). */
    private static File guest(String layout, String jbroot, String accounts) throws IOException {
        File root = Files.createTempDirectory("accounts").toFile().getCanonicalFile();
        write(new File(root, DaemonClient.BOOTSTRAP_RECORD_REL), "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict>"
                + "<key>layout</key><string>" + layout + "</string>"
                + "<key>jbroot</key><string>" + jbroot + "</string>"
                + "<key>tag</key><string>v1</string></dict></plist>");
        if (accounts != null) write(accountsOf(root, jbroot), accounts);
        return root;
    }

    private static File accountsOf(File root, String jbroot) {
        return new File(root, (jbroot.startsWith("/var/") ? "private" : "") + jbroot + "/etc/master.passwd");
    }

    private static void write(File file, String text) throws IOException {
        file.getParentFile().mkdirs();
        Files.write(file.toPath(), text.getBytes(StandardCharsets.UTF_8));
    }

    private static String text(File file) throws IOException {
        return new String(Files.readAllBytes(file.toPath()), StandardCharsets.UTF_8);
    }

    private static String hashOf(String accounts, String name) {
        for (String line : accounts.split("\n")) if (line.startsWith(name + ":")) return line.split(":", -1)[1];
        throw new AssertionError("no " + name);
    }

    private static void sha512Crypt() {
        // From openssl passwd -6: longer than a digest, and not ASCII.
        String[][] known = {
            {"alpine", SHA_ALPINE},
            {"correct-horse-battery-staple-and-some-more-to-pass-sixty-four-bytes-0123456789",
                "$6$saltsalt$9X6J26tfAwAZd8fF3tINlNBaB1leMuOh60Zwbwn20EhSVw23AUroRPwRvcd8EU9MugUTUH9eD6M699mdAyEUT/"},
            {"p\u00e4ssw\u00f6rd-\u5bc6\u7801",
                "$6$x$HrzIY.PnGHwpRPrSooKhluJBTLODtvdu6zBG1dt5d2cZehY0IiNIcvC0JUiGAGgrUf4jDIe1UH48LLrWPuQS00"},
            // From the specification: rounds of its own, a salt cut to 16.
            {"Hello world!", "$6$rounds=10000$saltstringsaltst$OW1/O6BYHV6BcXZu8QVeXbDWra3Oeqh0sbHbbMCVNSnCM/UrjmM0Dp8vOuZ"
                + "eHBy/YTBmSK6H9qs/y3RnOaw5v."},
        };
        for (String[] k : known) {
            check(Sha512Crypt.verify(k[0], k[1]), "verifies " + k[0]);
            check(!Sha512Crypt.verify(k[0] + "x", k[1]), "refuses another password for " + k[0]);
        }
        check(!Sha512Crypt.verify("alpine", DES_ALPINE), "another method is not verified");
        check(!Sha512Crypt.verify("alpine", "$6$rounds=999999999$salt$x"), "a hash of endless rounds is not tried");
        check(!Sha512Crypt.verify("alpine", "$6$rounds=x$salt$x") && !Sha512Crypt.verify("alpine", "$6$"), "damaged hashes");
        String one = Sha512Crypt.hash("secret"), two = Sha512Crypt.hash("secret");
        check(!one.equals(two), "every hash has its own salt");
        check(one.matches("\\$6\\$[./0-9A-Za-z]{16}\\$[./0-9A-Za-z]{86}") && Sha512Crypt.verify("secret", one), "a new hash: " + one);
    }

    private static void detection() throws IOException {
        String set = Sha512Crypt.hash("another");
        check(BootstrapAccounts.usesDefaultPassword(guest("roothide", ROOTHIDE, accounts(DES_ALPINE, DES_ALPINE))), "RootHide as seeded");
        check(BootstrapAccounts.usesDefaultPassword(guest("rootless", "/var/jb", accounts("!", SHA_ALPINE))), "rootless as shipped");
        check(BootstrapAccounts.usesDefaultPassword(guest("roothide", ROOTHIDE, accounts(DES_ALPINE, set))), "root alone");
        check(BootstrapAccounts.usesDefaultPassword(guest("roothide", ROOTHIDE, accounts(set, Sha512Crypt.hash("alpine")))), "set back to alpine");
        check(!BootstrapAccounts.usesDefaultPassword(guest("roothide", ROOTHIDE, accounts(set, set))), "changed");
        check(!BootstrapAccounts.usesDefaultPassword(guest("rootless", "/var/jb", accounts("!", "*"))), "locked");
        File none = guest("rootless", "/var/jb", null);
        check(!BootstrapAccounts.usesDefaultPassword(none) && BootstrapAccounts.file(none) == null, "no packages yet");
        File bare = Files.createTempDirectory("accounts").toFile();
        write(accountsOf(bare, "/var/jb"), accounts("!", SHA_ALPINE));
        check(!BootstrapAccounts.usesDefaultPassword(bare), "no bootstrap installed");
        // /var/jb as a link of iOS's, whose target is a path in iOS.
        File linked = guest("rootless", "/var/jb", null);
        write(new File(linked, "private/preboot/x/jb/etc/master.passwd"), accounts("!", SHA_ALPINE));
        Files.createSymbolicLink(new File(linked, "private/var/jb").toPath(), new File("/private/preboot/x/jb").toPath());
        check(BootstrapAccounts.usesDefaultPassword(linked), "/var/jb as a link");
        // A link out of iOS's files is not followed.
        File outside = guest("roothide", ROOTHIDE, accounts(DES_ALPINE, DES_ALPINE)), away = guest("roothide", ROOTHIDE, null);
        File etc = accountsOf(away, ROOTHIDE).getParentFile();
        etc.getParentFile().mkdirs();
        Files.createSymbolicLink(etc.toPath(), accountsOf(outside, ROOTHIDE).getParentFile().toPath());
        check(BootstrapAccounts.file(away) == null, "a link out of the root");
    }

    private static void change() throws IOException {
        File root = guest("roothide", ROOTHIDE, accounts(DES_ALPINE, DES_ALPINE));
        File file = accountsOf(root, ROOTHIDE);
        String before = text(file);
        File database = new File(file.getParentFile(), "spwd.db");
        write(database, "old");
        // The databases made before the phone's clock was set back an hour.
        long later = System.currentTimeMillis() + 3_600_000;
        check(database.setLastModified(later), "setLastModified");
        List<String> copied = new ArrayList<>();
        BootstrapAccounts.setPassword(root, "n:w p\u00e4ss", (from, to) -> {
            check(text(from).equals(before), "the owner is read before the file is replaced");
            check(PosixFilePermissions.toString(Files.getPosixFilePermissions(to.toPath())).equals("rw-------"), "never readable by others");
            copied.add(from.getName());
        });
        String after = text(file);
        check(copied.size() == 1, "the owner is copied");
        check(Sha512Crypt.verify("n:w p\u00e4ss", hashOf(after, "root")) && Sha512Crypt.verify("n:w p\u00e4ss", hashOf(after, "mobile")), "both accounts");
        check(!hashOf(after, "root").equals(hashOf(after, "mobile")), "a salt each");
        check(after.replace(hashOf(after, "root"), DES_ALPINE).replace(hashOf(after, "mobile"), DES_ALPINE).equals(before), "nothing else changes");
        check(file.lastModified() > database.lastModified(), "newer than the databases, so that they are made again");
        check(BootstrapAccounts.pending(root), "not in effect while the databases are the old ones");
        check(database.setLastModified(file.lastModified()) && BootstrapAccounts.pending(root), "not with one that was never made");
        write(new File(file.getParentFile(), "pwd.db"), "new");
        check(new File(file.getParentFile(), "pwd.db").setLastModified(file.lastModified())
                && !BootstrapAccounts.pending(root), "in effect once both are as new");
        long first = file.lastModified();
        BootstrapAccounts.setPassword(root, "n:w p\u00e4ss", (from, to) -> { });
        check(file.lastModified() > first && BootstrapAccounts.pending(root), "a second change is newer than the first");
        check(!BootstrapAccounts.usesDefaultPassword(root), "no longer the default");
        check(file.getParentFile().list().length == 3, "nothing is left behind");

        File rootless = guest("rootless", "/var/jb", accounts("!", SHA_ALPINE));
        BootstrapAccounts.setPassword(rootless, "new", (from, to) -> { });
        String text = text(accountsOf(rootless, "/var/jb"));
        check(hashOf(text, "root").equals("!"), "a root that cannot sign in still cannot");
        check(Sha512Crypt.verify("new", hashOf(text, "mobile")), "mobile");

        check(BootstrapAccounts.pending(rootless), "not in effect before there are databases");
        File ahead = accountsOf(rootless, "/var/jb");
        check(ahead.setLastModified(later), "setLastModified");
        BootstrapAccounts.setPassword(rootless, "newer", (from, to) -> { });
        check(ahead.lastModified() > later, "newer than the file it replaces, whatever the clock says");

        File locked = guest("roothide", ROOTHIDE, accounts(DES_ALPINE, "*" + SHA_ALPINE));
        BootstrapAccounts.setPassword(locked, "new", (from, to) -> { });
        text = text(accountsOf(locked, ROOTHIDE));
        check(hashOf(text, "mobile").equals("*" + SHA_ALPINE), "a locked mobile stays locked");
        check(Sha512Crypt.verify("new", hashOf(text, "root")), "root beside a locked mobile");

        File both = guest("rootless", "/var/jb", accounts("!", "*"));
        try {
            BootstrapAccounts.setPassword(both, "new", (from, to) -> { });
            throw new AssertionError("nothing to change is reported");
        } catch (IOException e) {
            check(text(accountsOf(both, "/var/jb")).equals(accounts("!", "*")), "both stay locked");
        }

        File failing = guest("roothide", ROOTHIDE, before);
        try {
            BootstrapAccounts.setPassword(failing, "new", (from, to) -> { throw new IOException("no xattrs"); });
            throw new AssertionError("a failure is reported");
        } catch (IOException e) {
            check("no xattrs".equals(e.getMessage()), e.toString());
        }
        File kept = accountsOf(failing, ROOTHIDE);
        check(text(kept).equals(before) && kept.getParentFile().list().length == 1, "a failure changes nothing");
    }

    public static void main(String[] args) throws IOException {
        sha512Crypt();
        detection();
        change();
        System.out.println("BootstrapAccountsTest: OK");
    }

    private BootstrapAccountsTest() { }
}
