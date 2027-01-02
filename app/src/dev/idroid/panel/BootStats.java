// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** One local boot. All timestamps are elapsedRealtime milliseconds. */
final class BootStats {
    final long start;
    long launched = -1, connected = -1, ready = -1, first = -1, last = -1;
    long sampled = -1, fps = -1;
    int displayHz;
    boolean failed, gpu, serviceGpu;
    Process child;

    // A long boot is a reason to offer help, never to decide the guest has hung.
    // First boot builds the LaunchServices database and Home Screen layout.
    enum Waiting { PREPARATION, PANEL, FRAME, HOME }
    private long offerAt = -1;
    private boolean restarting;

    synchronized void watchPhone(boolean firstBoot) {
        offerAt = start + (firstBoot ? 180_000 : 60_000);
    }

    synchronized void dismissHelp() {
        offerAt = -1;
    }

    synchronized Waiting waiting(long now) {
        if (offerAt < 0 || now < offerAt || ready >= 0 || ended()) return null;
        if (launched < 0) return Waiting.PREPARATION;
        if (connected < 0) return Waiting.PANEL;
        return first < 0 ? Waiting.FRAME : Waiting.HOME;
    }

    // A restart may still be in the worker while its replacement is preparing the next boot.
    synchronized Waiting help(long now) {
        return restarting ? null : waiting(now);
    }

    synchronized boolean beginRestart(long now) {
        Waiting stage = help(now);
        if (stage == null || stage == Waiting.PREPARATION) return false;
        restarting = true;
        return true;
    }

    synchronized void endRestart() { restarting = false; }

    static boolean decoderFlag(String option) {
        return "--avc-decoder".equals(option) || "--hevc-decoder".equals(option)
                || "--vp9-decoder".equals(option) || "--av1-decoder".equals(option);
    }

    static final int MAX_LAN_LISTEN_PORTS = 16;

    static String parseLanListenPorts(String raw) {
        if (raw == null) return "";
        String trimmed = raw.trim();
        if (trimmed.isEmpty()) return "";
        java.util.TreeSet<Integer> ports = new java.util.TreeSet<>();
        for (String token : trimmed.split("[,\\s]+")) {
            if (token.isEmpty()) continue;
            for (int i = 0; i < token.length(); i++) {
                char c = token.charAt(i);
                if (c < '0' || c > '9') return null;
            }
            int port;
            try {
                port = Integer.parseInt(token);
            } catch (NumberFormatException e) {
                return null;
            }
            if (port < 1024 || port > 65535) return null;
            ports.add(port);
            if (ports.size() > MAX_LAN_LISTEN_PORTS) return null;
        }
        StringBuilder sb = new StringBuilder();
        for (int port : ports) {
            if (sb.length() > 0) sb.append(',');
            sb.append(port);
        }
        return sb.toString();
    }

    static String normalizeLanListenPorts(String raw) {
        String parsed = parseLanListenPorts(raw);
        return parsed == null ? "" : parsed;
    }

    static String formatLanListenPorts(String raw) {
        return normalizeLanListenPorts(raw).replace(",", ", ");
    }

    // Option widths from kernel/main.cpp: the number of argv entries an option and its
    // values take. The input-device options (--keyboard, --mouse, --gamepad) take six values.
    static int optionWidth(String arg) {
        if ("--keyboard".equals(arg) || "--mouse".equals(arg) || "--gamepad".equals(arg)) return 7;
        if ("--direct-lookup".equals(arg) || "--carplay-bluetooth".equals(arg) || "--carplay".equals(arg)
                || "--no-carplay".equals(arg)) return 1;
        return "--no-qos-nice".equals(arg) || "--packages".equals(arg)
                || "--tweaks".equals(arg) || decoderFlag(arg) || "--pacga-trap".equals(arg)
                || "--home-cores".equals(arg) || "--adaptive-phase".equals(arg)
                || "--no-frame-pace".equals(arg) ? 1 : 2;
    }

    enum CarPlayMode { OFF, BLUETOOTH, DISPLAY }

    /**
     * Takes the CarPlay options out of ikernel.args. Wireless CarPlay is on without any:
     * --no-carplay turns it off, and --carplay-bluetooth without --carplay leaves the
     * display out. It stays off beside a guest program. An option's value and that
     * program's arguments are opaque.
     */
    static CarPlayMode takeCarPlay(java.util.List<String> args) {
        boolean off = takeFlag(args, "--no-carplay");
        boolean bluetooth = takeFlag(args, "--carplay-bluetooth");
        boolean display = takeFlag(args, "--carplay");
        if (off || guestProgram(args)) return CarPlayMode.OFF;
        return bluetooth && !display ? CarPlayMode.BLUETOOTH : CarPlayMode.DISPLAY;
    }

    private static boolean guestProgram(java.util.List<String> args) {
        int i = 0;
        while (i < args.size()) {
            String option = args.get(i);
            if (!option.startsWith("-") || "--".equals(option)) return true;
            i += optionWidth(option);
        }
        return i != args.size();
    }

    private static boolean takeFlag(java.util.List<String> args, String flag) {
        boolean enabled = false;
        int i = 0;
        while (i < args.size()) {
            String option = args.get(i);
            if (!option.startsWith("-") || "--".equals(option)) return false;
            if (flag.equals(option)) {
                args.remove(i);
                enabled = true;
            } else i += optionWidth(option);
        }
        return enabled && i == args.size();
    }

    /** Keep developer arguments intact while excluding package flags on guests without bootstrap support. */
    static java.util.List<String> withoutPhonePackageFlags(java.util.List<String> args) {
        java.util.List<String> result = new java.util.ArrayList<>();
        for (int i = 0; i < args.size(); ) {
            String option = args.get(i++);
            if (!option.startsWith("-")) {
                result.add(option);
                result.addAll(args.subList(i, args.size()));
                break;
            }
            if ("--packages".equals(option) || "--tweaks".equals(option)) continue;
            result.add(option);
            int width = optionWidth(option);
            for (int n = 1; n < width && i < args.size(); ++n) result.add(args.get(i++));
        }
        return result;
    }

    private static int[] parsePanelSpec(String spec) {
        if (spec == null) return null;
        int n = spec.length();
        int i = 0;
        while (i < n && Character.isWhitespace(spec.charAt(i))) i++;
        long w = 0;
        int start = i;
        while (i < n && spec.charAt(i) >= '0' && spec.charAt(i) <= '9') {
            w = Math.min(1_000_001, w * 10 + (spec.charAt(i++) - '0'));
        }
        if (i == start || i >= n || spec.charAt(i) != 'x') return null;
        i++;
        long h = 0;
        start = i;
        while (i < n && spec.charAt(i) >= '0' && spec.charAt(i) <= '9') {
            h = Math.min(1_000_001, h * 10 + (spec.charAt(i++) - '0'));
        }
        if (i == start || w < 320 || w > 4096 || h < 320 || h > 4096) return null;
        long ppi = 0;
        if (i < n && spec.charAt(i) == '@') {
            i++;
            start = i;
            while (i < n && spec.charAt(i) >= '0' && spec.charAt(i) <= '9') {
                ppi = Math.min(1_000_001, ppi * 10 + (spec.charAt(i++) - '0'));
            }
            if (i == start) ppi = 0;
        }
        return new int[] {(int) w, (int) h, (int) ppi};
    }

    /**
     * Resolves the macOS panel spec ikernel actually boots with: the app's default
     * "WxH@PPI" followed by the last valid --panel in ikernel.args, matching
     * kernel/main.cpp (options stop at the guest executable; a valid width/height
     * overrides the dimensions, a valid PPI in 120..1000 overrides the PPI, and an
     * omitted or invalid PPI keeps the previous one). fwprep generates the macOS display
     * override from this spec before GuestFiles.install, so a developer --panel whose
     * aspect differs from the Android display gets the matching override.
     */
    static String resolvePanelSpec(String defaultSpec, java.util.List<String> extra) {
        int[] spec = parsePanelSpec(defaultSpec);
        if (spec == null) return defaultSpec;
        if (extra != null) {
            for (int i = 0; i < extra.size(); ) {
                String option = extra.get(i++);
                if (option == null || !option.startsWith("-")) break;
                int width = optionWidth(option);
                if (width == 1) continue;
                if (i + width - 1 > extra.size()) break;
                if (width > 2) {
                    i += width - 1;
                    continue;
                }
                String value = extra.get(i++);
                if (!"--panel".equals(option)) continue;
                int[] next = parsePanelSpec(value);
                if (next == null) continue;
                spec[0] = next[0];
                spec[1] = next[1];
                if (next[2] >= 120 && next[2] <= 1000) spec[2] = next[2];
            }
        }
        return spec[0] + "x" + spec[1] + "@" + spec[2];
    }

    /** Portrait state of the effective panel, or null until its geometry is known. */
    static Boolean macPanelPortrait(String panelSpec) {
        int[] dimensions = parsePanelSpec(panelSpec);
        return dimensions == null ? null : dimensions[1] > dimensions[0];
    }

    /** Returns "WxH" from an effective panel spec ("WxH" or "WxH@PPI"), or null when invalid. */
    static String macPanelMode(String panelSpec) {
        int[] dimensions = parsePanelSpec(panelSpec);
        return dimensions == null ? null : dimensions[0] + "x" + dimensions[1];
    }

    /** Whether macOS is running with a known panel spec different from the next boot's. */
    static boolean macDesktopRestartNeeded(String runningSpec, String effectiveSpec) {
        return runningSpec != null && !runningSpec.equals(effectiveSpec);
    }

    // ikernel takes options up to the guest executable (kernel/main.cpp), each taking the
    // width optionWidth gives.
    static boolean requestsGpu(java.util.List<String> command) {
        boolean gpu = false;
        for (int i = 1; i < command.size(); ) {
            String option = command.get(i++);
            if (!option.startsWith("-")) break;
            int width = optionWidth(option);
            if (width == 1) continue;
            if (i + width - 1 > command.size()) break;
            if (width == 2 && "--gpu".equals(option)) gpu = !command.get(i).isEmpty();
            i += width - 1;
        }
        return gpu;
    }

    /** Last --dynamic-island mode in extra ikernel arguments, or null when not overridden. */
    static String dynamicIslandOverride(java.util.List<String> extra) {
        String mode = null;
        for (int i = 0; i < extra.size(); ) {
            String option = extra.get(i++);
            if (!option.startsWith("-")) break;
            int width = optionWidth(option);
            if (width == 1) continue;
            if (i + width - 1 > extra.size()) break;
            if (width == 2 && "--dynamic-island".equals(option)) mode = extra.get(i);
            i += width - 1;
        }
        return mode;
    }

    /** Effective Dynamic Island mode from the Settings value and any ikernel.args override. */
    static String resolveDynamicIslandMode(String configured, java.util.List<String> extra) {
        String override = dynamicIslandOverride(extra);
        String mode = override != null ? override : configured;
        return "activities".equals(mode) || "always".equals(mode) ? mode : "off";
    }

    /** Whether the running system is drawn on the CPU. One that this process did not boot has no BootStats. */
    static boolean cpuDisplay(BootStats boot, boolean reattachedCpu) {
        return boot != null ? boot.cpuDisplay() : reattachedCpu;
    }

    // A GPU host serving only wallpapers still leaves display rendering to the CPU.
    synchronized boolean cpuDisplay() {
        return launched >= 0 && !ended() && (!gpu || serviceGpu);
    }

    synchronized boolean ended() {
        return failed || (child != null && !child.isAlive());
    }
    private long frames, since;

    BootStats(long now, long baseline) {
        start = since = now;
        frames = baseline;
    }

    synchronized void sample(long now, long count, int hz) {
        if (now <= since) return;
        if (count > frames) {
            if (first < 0) first = now;
            last = now;
        }
        if (now - since >= 500 && count >= frames) {
            fps = Math.round((count - frames) * 1000.0 / (now - since));
            sampled = now;
            displayHz = hz;
        }
        frames = count;
        since = now;
    }

    synchronized void resume(long now, long count) {
        // Never pair frames from before a background interval with a new display.
        sampled = fps = -1;
        displayHz = 0;
        since = now;
        frames = count;
    }

    synchronized void connection(long now) {
        if (connected < 0) connected = now;
    }

    synchronized void home(long now) {
        if (ready < 0) ready = now;
    }

    private boolean shown;

    /** The panel gave up its boot screen for this boot's iOS (PanelView). */
    synchronized void show() {
        shown = true;
    }

    /** Whether this boot's iOS has been on the panel: if it ends now, it did not fail to start. */
    synchronized boolean wasShown() {
        return shown;
    }
}
