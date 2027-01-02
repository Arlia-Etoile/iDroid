// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public class BootStatsTest {
    private static void expect(BootStats b, long at, BootStats.Waiting expected) {
        if (b.help(at) != expected)
            throw new AssertionError("at " + at + " expected " + expected + " got " + b.help(at));
    }

    private static void slowBoot() {
        BootStats phone = new BootStats(100, 70);
        expect(phone, 999999, null);  // other devices and custom programs never opt in
        phone.watchPhone(false);
        expect(phone, 60099, null);
        expect(phone, 60100, BootStats.Waiting.PREPARATION);
        phone.launched = 61000;
        expect(phone, 62000, BootStats.Waiting.PANEL);
        phone.connection(63000);
        phone.sample(64000, 70, 60);  // frames of an earlier guest do not count
        expect(phone, 64000, BootStats.Waiting.FRAME);
        phone.sample(65000, 71, 60);
        expect(phone, 65000, BootStats.Waiting.HOME);
        phone.home(66000);
        phone.sample(300000, 71, 60);  // a static Home Screen
        expect(phone, 300000, null);

        BootStats first = new BootStats(100, 0);
        first.watchPhone(true);
        first.launched = 1000;
        first.resume(179000, 99);
        expect(first, 180099, null);
        expect(first, 180100, BootStats.Waiting.PANEL);
        if (!first.beginRestart(180100) || first.beginRestart(180100)) throw new AssertionError();
        expect(first, 180101, null);
        BootStats replacement = new BootStats(181000, 0);
        replacement.watchPhone(false);
        expect(replacement, 241000, BootStats.Waiting.PREPARATION);
        if (replacement.beginRestart(241000)) throw new AssertionError("cannot stop preparation");
        expect(first, 241000, null);
        first.endRestart();
        expect(first, 241001, BootStats.Waiting.PANEL);
        first.dismissHelp();
        expect(first, 500000, null);

        BootStats next = new BootStats(500000, 0);
        next.watchPhone(false);
        expect(next, 560000, BootStats.Waiting.PREPARATION);
        next.failed = true;
        expect(next, 560001, null);
    }

    private static void checkPanelSpec(String base, java.util.List<String> extra, String expected) {
        String got = BootStats.resolvePanelSpec(base, extra);
        if (!expected.equals(got))
            throw new AssertionError("panel spec for " + extra + ": expected " + expected + " got " + got);
    }

    private static void carPlay(BootStats.CarPlayMode expected, String args, String left) {
        java.util.List<String> list = words(args);
        BootStats.CarPlayMode got = BootStats.takeCarPlay(list);
        if (got != expected || !list.equals(words(left)))
            throw new AssertionError("CarPlay for \"" + args + "\": " + got + ", left " + list);
    }

    private static java.util.List<String> words(String line) {
        return new java.util.ArrayList<>(line.isEmpty() ? java.util.Collections.<String>emptyList()
                : java.util.Arrays.asList(line.split(" ")));
    }

    public static void main(String[] args) {
        if (!Boolean.TRUE.equals(BootStats.macPanelPortrait("650x1440@144")))
            throw new AssertionError("running portrait panel");
        if (!Boolean.FALSE.equals(BootStats.macPanelPortrait("1440x650@144")))
            throw new AssertionError("running landscape panel");
        if (BootStats.macPanelPortrait(null) != null || BootStats.macPanelPortrait("") != null
                || BootStats.macPanelPortrait("invalid") != null)
            throw new AssertionError("unknown geometry must not force a rotation");
        String portraitBoot = BootStats.resolvePanelSpec("650x1440@144",
                java.util.Arrays.asList("--panel", "1920x1080@160"));
        if (!Boolean.FALSE.equals(BootStats.macPanelPortrait(portraitBoot)))
            throw new AssertionError("effective panel override wins over portrait preference");
        if (!"3840x2512".equals(BootStats.macPanelMode("3840x2512@480"))
                || !"1920x1080".equals(BootStats.macPanelMode("1920x1080"))
                || BootStats.macPanelMode(null) != null
                || BootStats.macPanelMode("") != null
                || BootStats.macPanelMode("5000x1080@160") != null
                || BootStats.macPanelMode("invalid") != null)
            throw new AssertionError("macPanelMode");
        String hiResOverride = BootStats.resolvePanelSpec("2560x1674@480",
                java.util.Arrays.asList("--panel", "3840x2512@480"));
        if (!"3840x2512".equals(BootStats.macPanelMode(hiResOverride)))
            throw new AssertionError("macPanelMode after --panel override");
        slowBoot();
        carPlay(BootStats.CarPlayMode.DISPLAY, "", "");
        carPlay(BootStats.CarPlayMode.DISPLAY, "--packages --panel 1x1@1", "--packages --panel 1x1@1");
        carPlay(BootStats.CarPlayMode.DISPLAY, "--carplay --packages --carplay", "--packages");
        carPlay(BootStats.CarPlayMode.DISPLAY, "--carplay-bluetooth --carplay", "");
        carPlay(BootStats.CarPlayMode.BLUETOOTH, "--packages --carplay-bluetooth", "--packages");
        carPlay(BootStats.CarPlayMode.OFF, "--no-carplay --packages", "--packages");
        carPlay(BootStats.CarPlayMode.OFF, "--carplay --no-carplay --carplay-bluetooth", "");
        // An option's value is not an option, whatever it says.
        carPlay(BootStats.CarPlayMode.DISPLAY, "--serial --no-carplay", "--serial --no-carplay");
        carPlay(BootStats.CarPlayMode.DISPLAY, "--serial --carplay-bluetooth --keyboard 0 1 2 3 4 --no-carplay",
                "--serial --carplay-bluetooth --keyboard 0 1 2 3 4 --no-carplay");
        // Neither a guest program nor its arguments start CarPlay.
        carPlay(BootStats.CarPlayMode.OFF, "/bin/test", "/bin/test");
        carPlay(BootStats.CarPlayMode.OFF, "--carplay --packages /bin/test --carplay", "--packages /bin/test --carplay");
        carPlay(BootStats.CarPlayMode.OFF, "--carplay-bluetooth -- --carplay", "-- --carplay");
        carPlay(BootStats.CarPlayMode.OFF, "--serial", "--serial");  // ikernel refuses these
        java.util.List<String> filtered = BootStats.withoutPhonePackageFlags(java.util.Arrays.asList(
                "--packages", "--guest-env", "VALUE=--tweaks", "--tweaks", "--gpu", "@host",
                "/bin/example", "--packages"));
        if (!filtered.equals(java.util.Arrays.asList("--guest-env", "VALUE=--tweaks",
                "--gpu", "@host", "/bin/example", "--packages")))
            throw new AssertionError("phone-only flags must not leak to iPad or consume option values");
        for (String flag : new String[]{"--avc-decoder", "--hevc-decoder", "--vp9-decoder", "--av1-decoder",
                "--pacga-trap", "--home-cores"}) {
            filtered = BootStats.withoutPhonePackageFlags(java.util.Arrays.asList(
                    flag, "--packages", "--tweaks", "--gpu", "@host"));
            if (!filtered.equals(java.util.Arrays.asList(flag, "--gpu", "@host")))
                throw new AssertionError("package flags after " + flag + " must be removed");
        }
        filtered = BootStats.withoutPhonePackageFlags(java.util.Arrays.asList(
                "--lan-listen-ports", "2222,8050", "--packages", "--tweaks", "--gpu", "@host"));
        if (!filtered.equals(java.util.Arrays.asList("--lan-listen-ports", "2222,8050", "--gpu", "@host")))
            throw new AssertionError("package flags after --lan-listen-ports must be removed");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--root", "dir", "--gpu", "@host")))
            throw new AssertionError("GPU host");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--packages", "--gpu", "@host")))
            throw new AssertionError("GPU after package flag");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--packages", "--tweaks", "--gpu", "@host")))
            throw new AssertionError("GPU after tweak flag");
        if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--dynamic-island", "always", "--gpu", "@host")))
            throw new AssertionError("GPU after the Dynamic Island's mode");
        for (String flag : new String[]{"--no-qos-nice", "--pacga-trap", "--home-cores", "--adaptive-phase", "--no-frame-pace",
                "--direct-lookup", "--carplay", "--no-carplay", "--carplay-bluetooth", "--avc-decoder", "--hevc-decoder", "--vp9-decoder", "--av1-decoder"}) {
            if (BootStats.optionWidth(flag) != 1) throw new AssertionError("expected width 1 for " + flag);
            if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", flag, "--gpu", "@host")))
                throw new AssertionError("GPU host after " + flag);
            if (!BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--only", flag, "--gpu", "@host")))
                throw new AssertionError("GPU host after value " + flag);
            for (String[] command : new String[][]{
                    {"ikernel", flag, "--only", "--gpu", "--refresh", "60"},
                    {"ikernel", "--only", flag, "/bin/example", "--gpu", "socket"},
                    {"ikernel", flag, "/bin/example", "--gpu", "socket"},
                    {"ikernel", "--gpu", "@host", flag, "--gpu", ""}
            }) {
                if (BootStats.requestsGpu(java.util.Arrays.asList(command)))
                    throw new AssertionError("CPU mode with " + flag);
            }
        }
        for (String opt : new String[]{"--gpu", "--serial", "--only", null}) {
            if (BootStats.optionWidth(opt) != 2) throw new AssertionError("expected width 2 for " + opt);
        }
        for (String[] command : new String[][]{
                {"ikernel", "--root", "dir", "/bin/example", "--gpu", "socket"},
                {"ikernel", "--only", "--gpu", "--refresh", "60"},
                {"ikernel", "--gpu-not", "camera", "--gpu-record", "file"},
                {"ikernel", "--gpu"},
                {"ikernel", "--gpu", ""}
        }) {
            if (BootStats.requestsGpu(java.util.Arrays.asList(command))) throw new AssertionError("CPU mode");
        }
        BootStats b = new BootStats(100, 500);
        if (b.ended()) throw new AssertionError();
        BootStats failure = new BootStats(100, 0);
        failure.failed = true;
        if (!failure.ended() || b.ended()) throw new AssertionError();
        b.sample(1100, 500, 60);
        if (b.first != -1 || b.fps != 0) throw new AssertionError();
        b.connection(1200);
        b.home(1400);
        b.sample(2100, 560, 120);
        if (b.first != 2100 || b.fps != 60 || b.displayHz != 120) throw new AssertionError();
        b.sample(3100, 560, 120);
        b.home(3200);
        b.connection(3300);
        if (b.last != 2100 || b.fps != 0 || b.ready != 1400 || b.connected != 1200)
            throw new AssertionError();
        b.resume(9000, 20);
        b.sample(9100, 20, 60);
        if (b.sampled != -1 || b.fps != -1 || b.displayHz != 0 || b.last != 2100)
            throw new AssertionError("stale sample after resume");
        b.sample(11100, 60, 60);
        if (b.fps != 20 || b.displayHz != 60 || b.first != 2100) throw new AssertionError();

        // Effective macOS panel spec: last valid --panel before the program wins, like kernel/main.cpp.
        String base = "2560x1920@440";
        checkPanelSpec(base, java.util.Collections.<String>emptyList(), base);
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--panel", "1920x1080@160", "--panel", "2560x1600@227"), "2560x1600@227");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--panel", "1920x1080@160", "--panel", "10x10@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080"), "1920x1080@440");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080@50"), "1920x1080@440");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "1920x1080@abc"), "1920x1080@440");
        checkPanelSpec(base, java.util.Arrays.asList("--panel", "5000x1080@160"), base);
        checkPanelSpec(base, java.util.Arrays.asList("--panel"), base);
        checkPanelSpec(base, java.util.Arrays.asList(
                "--packages", "--panel", "1920x1080@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--home-cores", "--panel", "1920x1080@160"), "1920x1080@160");
        checkPanelSpec(base, java.util.Arrays.asList(
                "--only", "--panel", "1920x1080@160"), base);
        checkPanelSpec(base, java.util.Arrays.asList(
                "/bin/example", "--panel", "1920x1080@160"), base);

        // Restart comparison: an unchanged persistent override must not prompt a restart.
        java.util.List<String> persistentOverride =
                java.util.Arrays.asList("--panel", "1920x1080@160");
        String runningOverride = BootStats.resolvePanelSpec(base, persistentOverride);
        String nextOverride = BootStats.resolvePanelSpec(base, persistentOverride);
        if (BootStats.macDesktopRestartNeeded(runningOverride, nextOverride))
            throw new AssertionError("unchanged persistent --panel override prompted a restart");
        if (!BootStats.macDesktopRestartNeeded(runningOverride, base))
            throw new AssertionError("changing the desktop preset must prompt a restart");
        if (BootStats.macDesktopRestartNeeded(null, base))
            throw new AssertionError("not running: open without a restart prompt");
        if (!BootStats.macDesktopRestartNeeded("", base))
            throw new AssertionError("unknown running spec: offer the restart prompt");

        // Input-device options take six values; scanners must skip all of them.
        for (String flag : new String[]{"--keyboard", "--mouse", "--gamepad"}) {
            if (BootStats.optionWidth(flag) != 7) throw new AssertionError("width 7 for " + flag);
            java.util.List<String> cmd = new java.util.ArrayList<>(java.util.Arrays.asList(
                    "ikernel", flag, "0", "1", "2", "3", "uuid", "name", "--gpu", "@host"));
            if (!BootStats.requestsGpu(cmd)) throw new AssertionError("GPU after " + flag);
            java.util.List<String> deviceFiltered = BootStats.withoutPhonePackageFlags(java.util.Arrays.asList(
                    flag, "0", "1", "2", "3", "uuid", "name", "--packages", "--tweaks", "--gpu", "@host"));
            if (!deviceFiltered.equals(java.util.Arrays.asList(
                    flag, "0", "1", "2", "3", "uuid", "name", "--gpu", "@host")))
                throw new AssertionError("device args after " + flag + ": " + deviceFiltered);
            checkPanelSpec(base, java.util.Arrays.asList(
                    flag, "0", "1", "2", "3", "uuid", "name", "--panel", "1920x1080@160"), "1920x1080@160");
        }
        if (!"off".equals(BootStats.resolveDynamicIslandMode(null, java.util.Collections.<String>emptyList()))
                || !"off".equals(BootStats.resolveDynamicIslandMode("bogus", java.util.Collections.<String>emptyList()))
                || !"always".equals(BootStats.resolveDynamicIslandMode("always", java.util.Collections.<String>emptyList()))
                || !"always".equals(BootStats.resolveDynamicIslandMode("off", java.util.Arrays.asList("--dynamic-island", "always")))
                || !"activities".equals(BootStats.resolveDynamicIslandMode("always",
                        java.util.Arrays.asList("--dynamic-island", "always", "--dynamic-island", "activities")))
                || !"always".equals(BootStats.resolveDynamicIslandMode("always",
                        java.util.Arrays.asList("--only", "--dynamic-island", "activities")))
                || !"always".equals(BootStats.resolveDynamicIslandMode("always",
                        java.util.Arrays.asList("/bin/example", "--dynamic-island", "activities")))
                || !"always".equals(BootStats.resolveDynamicIslandMode("off",
                        java.util.Arrays.asList("--keyboard", "0", "1", "2", "3", "uuid", "name", "--dynamic-island", "always")))
                || !"always".equals(BootStats.resolveDynamicIslandMode("off",
                        java.util.Arrays.asList("--no-frame-pace", "--dynamic-island", "always")))
                || !"activities".equals(BootStats.resolveDynamicIslandMode("always",
                        java.util.Arrays.asList("--adaptive-phase", "--dynamic-island", "activities")))
                || BootStats.dynamicIslandOverride(java.util.Arrays.asList("--only", "--dynamic-island")) != null
                || !"always".equals(BootStats.dynamicIslandOverride(java.util.Arrays.asList("--dynamic-island", "always"))))
            throw new AssertionError("dynamic island mode resolution");
        BootStats renderer = new BootStats(100, 0);
        if (renderer.cpuDisplay()) throw new AssertionError("renderer unresolved");
        renderer.launched = 101;
        if (!renderer.cpuDisplay()) throw new AssertionError("CPU only");
        renderer.gpu = true;
        if (renderer.cpuDisplay()) throw new AssertionError("successful GPU");
        renderer.serviceGpu = true;
        if (!renderer.cpuDisplay()) throw new AssertionError("wallpaper GPU");
        renderer.failed = true;
        if (renderer.cpuDisplay()) throw new AssertionError("stale renderer");
        if (!BootStats.cpuDisplay(null, true)) throw new AssertionError("reattached CPU guest");
        if (BootStats.cpuDisplay(null, false)) throw new AssertionError("reattached GPU guest");
        if (BootStats.cpuDisplay(renderer, true)) throw new AssertionError("reattachment outlived a boot");
        if (BootStats.optionWidth("--lan-listen-ports") != 2
                || !BootStats.requestsGpu(java.util.Arrays.asList("ikernel", "--lan-listen-ports", "2222,8050", "--gpu", "@host"))
                || !"".equals(BootStats.parseLanListenPorts(null))
                || !"".equals(BootStats.parseLanListenPorts("   "))
                || !"2222".equals(BootStats.parseLanListenPorts("2222"))
                || !"2222,8050".equals(BootStats.parseLanListenPorts("8050, 2222 8050"))
                || !"2222, 8050".equals(BootStats.formatLanListenPorts("8050,2222"))
                || BootStats.parseLanListenPorts("22") != null
                || BootStats.parseLanListenPorts("0") != null
                || BootStats.parseLanListenPorts("65536") != null
                || BootStats.parseLanListenPorts("abc") != null
                || BootStats.parseLanListenPorts("-1") != null
                || BootStats.parseLanListenPorts("1024,1025,1026,1027,1028,1029,1030,1031,1032,1033,1034,1035,1036,1037,1038,1039,1040") != null)
            throw new AssertionError("lan listen ports validation");
        System.out.println("BootStats OK");
    }
}
