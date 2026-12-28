// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/**
 * Host JVM unit tests for Pin's Exynos 990 detection: only /proc/cpuinfo text carrying a
 * Mongoose-M5 core (Samsung implementer 0x53, part 0x004) is pinned; every other device
 * keeps its scheduler.
 */
public final class PinTest {
    private static int failures;

    private static void check(boolean cond, String msg) {
        if (!cond) {
            System.err.println("FAIL: " + msg);
            failures++;
        }
    }

    private static String block(int processor, String implementer, String part) {
        return "processor\t: " + processor + "\n"
            + "BogoMIPS\t: 48.00\n"
            + "Features\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp\n"
            + "CPU implementer\t: " + implementer + "\n"
            + "CPU architecture: 8\n"
            + "CPU variant\t: 0x4\n"
            + "CPU part\t: " + part + "\n"
            + "CPU revision\t: 3\n"
            + "\n";
    }

    // The Exynos 990: A55 0-3 (ARM 0x41, part 0xd05), A76 4-5 (0x41, 0xd0b), M5 6-7 (0x53, 0x004).
    private static final String EXYNOS_990 =
        "Processor\t: AArch64 Processor rev 1 (aarch64)\n"
        + "\n"
        + block(0, "0x41", "0xd05") + block(1, "0x41", "0xd05")
        + block(2, "0x41", "0xd05") + block(3, "0x41", "0xd05")
        + block(4, "0x41", "0xd0b") + block(5, "0x41", "0xd0b")
        + block(6, "0x53", "0x004") + block(7, "0x53", "0x004");

    private static void testExynos990IsPinned() {
        check(Pin.hasMongooseM5(EXYNOS_990), "the Exynos 990 has the M5 cores");
    }

    // The earlier Mongoose cores (M1 0x001, M3 0x002, M4 0x003) have no fault report: not pinned.
    private static void testOtherMongooseAreNotPinned() {
        check(!Pin.hasMongooseM5(block(0, "0x53", "0x001")), "M1 is not pinned");
        check(!Pin.hasMongooseM5(block(0, "0x53", "0x002")), "M3 is not pinned");
        check(!Pin.hasMongooseM5(block(0, "0x53", "0x003")), "M4 is not pinned");
    }

    // Snapdragon and the rest keep every core: their implementer is not Samsung's.
    private static void testOtherImplementersAreNotPinned() {
        check(!Pin.hasMongooseM5(block(0, "0x51", "0x004")), "part 0x004 under another implementer is not the M5");
        check(!Pin.hasMongooseM5(block(0, "0x41", "0xd0b")), "Cortex-A76 is not pinned");
    }

    private static void testUnknownTextIsNotPinned() {
        check(!Pin.hasMongooseM5(""), "empty text");
        check(!Pin.hasMongooseM5("processor\t: 0\nCPU part\t: 0x004\n"), "a part before any implementer");
        check(!Pin.hasMongooseM5("CPU part\t: xyz\n"), "a part that is not a number");
        check(!Pin.hasMongooseM5(block(0, "0x53", "0xd05")), "Samsung without the M5 part");
    }

    private static void testFormattingVariants() {
        check(Pin.hasMongooseM5("CPU implementer: 0x53\nCPU part: 0x004\n"), "a single space after the key");
        check(Pin.hasMongooseM5("CPU implementer\t: 53\nCPU part\t: 004\n"), "values without the 0x prefix");
        check(Pin.hasMongooseM5("CPU implementer\t: 0x53\nCPU part\t: 0x4\n"), "a short part number");
    }

    // Whatever the machine running the tests is, the device scan agrees with itself and does not throw.
    private static void testDeviceScanIsStable() {
        check(Pin.hasMongooseM5() == Pin.hasMongooseM5(), "the device scan is stable");
    }

    private static void testWrapVarargs() {
        String[] unpinned = Pin.wrap(false, "/path/libfwprep.so", "watch-timer");
        check(java.util.Arrays.equals(new String[]{"/path/libfwprep.so", "watch-timer"}, unpinned),
            "unpinned varargs command stays unchanged");
        String[] pinned = Pin.wrap(true, "/path/libfwprep.so", "watch-timer");
        check(java.util.Arrays.equals(
                new String[]{"/system/bin/taskset", "3f", "/path/libfwprep.so", "watch-timer"}, pinned),
            "pinned varargs command prepends taskset 3f");
    }

    private static void testWrapList() {
        java.util.List<String> unpinned = new java.util.ArrayList<>(
            java.util.Arrays.asList("/path/libfwprep.so", "watch-timer"));
        java.util.List<String> same = Pin.wrap(false, unpinned);
        check(same == unpinned
                && java.util.Arrays.asList("/path/libfwprep.so", "watch-timer").equals(unpinned),
            "unpinned list command stays unchanged");
        java.util.List<String> pinned = new java.util.ArrayList<>(
            java.util.Arrays.asList("/path/libfwprep.so", "watch-timer"));
        java.util.List<String> out = Pin.wrap(true, pinned);
        check(out == pinned
                && java.util.Arrays.asList("/system/bin/taskset", "3f", "/path/libfwprep.so", "watch-timer").equals(pinned),
            "pinned list command prepends taskset 3f in place");
    }

    public static void main(String[] args) {
        testExynos990IsPinned();
        testOtherMongooseAreNotPinned();
        testOtherImplementersAreNotPinned();
        testUnknownTextIsNotPinned();
        testFormattingVariants();
        testDeviceScanIsStable();
        testWrapVarargs();
        testWrapList();
        if (failures != 0) {
            System.err.println(failures + " PinTest failure(s)");
            System.exit(1);
        }
        System.out.println("PinTest: ok");
    }
}
