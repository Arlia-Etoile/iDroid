// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/** Android's cellular status in iOS's terms (CellularLink, kernel/cellular.h). */
final class CellularMapping {
    static final int CARRIER_BYTES = 61;
    static final int STATUS_NONE = 0;
    private static final int STATUS_NO_SERVICE = 2, STATUS_CONNECTED = 5;

    private CellularMapping() {}

    static int status(boolean radioOff, boolean callsInService, int type) {
        // Android may report the radio off before it clears the last reported network type.
        if (radioOff) return STATUS_NONE;
        // A data-only SIM may have a network even when it has no call service.
        return callsInService || type != 0 ? STATUS_CONNECTED : STATUS_NO_SERVICE;
    }

    /**
     * iOS's number for the network type (STStatusBarDataCellularEntry's), from Android's
     * TelephonyManager.NETWORK_TYPE_* and TelephonyDisplayInfo.OVERRIDE_NETWORK_TYPE_*.
     */
    static int type(int network, int override) {
        if (network == 18) return 0;               // IWLAN: calls over Wi-Fi
        switch (override) {
            case 1: return 6;                      // LTE_CA: iOS has no glyph for its LTE+ (9)
            case 2: return 7;                      // LTE_ADVANCED_PRO: 5GE
            case 3: return 10;                     // NR_NSA: 5G
            case 4: case 5: return 11;             // NR_NSA_MMWAVE, NR_ADVANCED: 5G+
        }
        switch (network) {
            case 1: case 16: return 2;             // GPRS, GSM
            case 2: return 3;                      // EDGE
            case 4: case 7: return 1;              // CDMA, 1xRTT
            case 3: case 5: case 6: case 8: case 9: case 10: case 12: case 14: case 15: case 17:
                return 4;                          // UMTS, EVDO, HSPA, eHRPD, HSPA+, TD-SCDMA: 3G
            case 13: return 6;                     // LTE
            case 20: return 10;                    // NR: 5G
            default: return 0;
        }
    }

    /** The carrier's name in UTF-8 with a NUL after it, cut between characters where it is too long. */
    static byte[] carrier(String name) {
        byte[] utf8 = name.trim().getBytes(StandardCharsets.UTF_8);
        int end = Math.min(utf8.length, CARRIER_BYTES - 1);
        while (end < utf8.length && end > 0 && (utf8[end] & 0xc0) == 0x80) end--;
        return Arrays.copyOf(Arrays.copyOf(utf8, end), CARRIER_BYTES);
    }
}
