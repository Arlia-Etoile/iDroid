// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/**
 * Exynos 990 build (Galaxy S20/S20+/Note20, tracks tiann/iDroid#1961): the Mongoose-M5 cores
 * (CPU 6-7) raise signal 11 for the guests of ikernel and for fwprep when they run on them,
 * and on stock firmware that becomes a kernel panic. Keeping the native helpers on the
 * remaining cores (taskset 3f: A55 0-3, A76 4-5) is the fix an S20+ user verified on stock
 * firmware: launchd reaches the panel and audio links, and nothing panics (#1961).
 *
 * Why a device-specific switch (AGENTS.md): the fault is in Samsung's M5 cores and the
 * vendor kernel around them. It reproduces on stock One UI — the last these devices got —
 * and on a current custom ROM (Android 17), on two different devices, and no update removed
 * it. An app cannot patch the cores or the kernel, so keeping the helpers off them is the
 * only fix available. Evidence: #1961 (S20+ on stock, Note20 Ultra on PixelOS), #4002 (an
 * S20 build carrying this pin reached the Home Screen).
 *
 * Only a device that actually has an M5 core is pinned, so every other device keeps its
 * scheduler and all of its cores. /proc/cpuinfo names Samsung as implementer 0x53 and the
 * M5 as part 0x004 (util-linux's lscpu-arm.c and pytorch/cpuinfo carry the same numbers).
 * The earlier Mongoose parts (0x001-0x003: M1, M3, M4) have no fault report and are left
 * alone. Every device with an M5 is an Exynos 990, where the M5 is the CPU 6-7 cluster:
 * that is what mask 3f excludes.
 */
final class Pin {
    private static final String TASKSET = "/system/bin/taskset";
    private static final String MASK = "3f";
    private static final long SAMSUNG = 0x53;  // MIDR implementer, Samsung
    private static final long M5 = 0x004;      // MIDR part, Mongoose-M5
    private static boolean mongoose;           // a positive M5 finding is cached; see hasMongooseM5()

    private Pin() { }

    /**
     * Whether this device has a Mongoose-M5 core, from /proc/cpuinfo. Only a positive finding
     * is cached: the kernel lists the online cores there, so a scan while the M5 cluster is
     * offline sees no M5, and a negative or unreadable result is read again next time rather
     * than settling the question for the app's lifetime.
     */
    static boolean hasMongooseM5() {
        if (mongoose) return true;
        boolean found;
        try (java.io.BufferedReader r =
                     new java.io.BufferedReader(new java.io.FileReader("/proc/cpuinfo"))) {
            StringBuilder text = new StringBuilder();
            String line;
            while ((line = r.readLine()) != null) text.append(line).append('\n');
            found = hasMongooseM5(text.toString());
        } catch (java.io.IOException e) {
            return false;  // unreadable now: leave the device as it is, and read again next time
        }
        mongoose = found;  // cache the positive; a negative is scanned again
        return found;
    }

    /**
     * Whether the given /proc/cpuinfo text has a Mongoose-M5 core. Each processor block names
     * its implementer before its part, and a block starts at a blank line or a new processor
     * line.
     */
    static boolean hasMongooseM5(String cpuinfo) {
        long implementer = -1;
        for (String line : cpuinfo.split("\n")) {
            if (line.isEmpty() || line.startsWith("processor")) {
                implementer = -1;
            } else if (line.startsWith("CPU implementer")) {
                implementer = hexValue(line);
            } else if (implementer == SAMSUNG && line.startsWith("CPU part") && hexValue(line) == M5) {
                return true;
            }
        }
        return false;
    }

    private static long hexValue(String line) {
        String v = line.substring(line.indexOf(':') + 1).trim();
        if (v.startsWith("0x") || v.startsWith("0X")) v = v.substring(2);
        try {
            return Long.parseLong(v, 16);
        } catch (NumberFormatException e) {
            return -1;
        }
    }

    /** Prepends taskset to a command list in place, on the devices that need it. */
    static java.util.List<String> wrap(java.util.List<String> cmd) {
        return wrap(applies(), cmd);
    }

    static java.util.List<String> wrap(boolean pin, java.util.List<String> cmd) {
        if (!pin) return cmd;
        cmd.add(0, TASKSET);
        cmd.add(1, MASK);
        return cmd;
    }

    /** Prepends taskset to varargs arguments. */
    static String[] wrap(String... cmd) {
        return wrap(applies(), cmd);
    }

    static String[] wrap(boolean pin, String... cmd) {
        if (!pin) return cmd;
        String[] out = new String[cmd.length + 2];
        out[0] = TASKSET;
        out[1] = MASK;
        System.arraycopy(cmd, 0, out, 2, cmd.length);
        return out;
    }

    private static boolean applies() {
        return hasMongooseM5() && new java.io.File(TASKSET).exists();
    }
}
