// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.charset.CharacterCodingException;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * Read only the Wi-Fi configuration and start-session announcements from
 * a selected CarPlay accessory. Supports both factory Apple iAP2 Wi-Fi
 * messages (0x5701 WiFiInformation, 0x5703 WiFiConfigurationInformation)
 * and direct session announcements (0x4301 CarPlayStartSession). Packet and
 * parameter layouts based on the 24B156 session and xcertplay 1.2.1,
 * Iap2Messages.kt. The original bytes go to the guest unchanged. No
 * connection state survives the RFCOMM port.
 */
final class BluetoothHandoff {
    interface Target {
        void handoff(String ssid, String passphrase, String host, int port);

        default void handoff(String ssid, String passphrase, String host, int port, int security) {
            handoff(ssid, passphrase, host, port);
        }

        default void handoff(String ssid, String passphrase, String host, int port, int security,
                boolean immediateFactory) {
            handoff(ssid, passphrase, host, port, security);
        }

        /** The channel is only a hint: 0 if the accessory did not name one. */
        default void handoff(String ssid, String passphrase, String host, int port, int security,
                boolean immediateFactory, int channel) {
            handoff(ssid, passphrase, host, port, security, immediateFactory);
        }

        /** Whether the network this accessory announced was approved and is still wanted. */
        default boolean joining() { return false; }

        /** Whether the only network request this target can make was made, even if it failed. */
        default boolean requested() { return false; }

        /** Whether a completed handoff attempt failed or no longer owns the active request. */
        default boolean requestSpent() { return false; }

        /** Cancel a deferred credential-only join without closing the target. */
        default void cancelDeferred() {}

        default void cancel() {}
    }

    private final Target target;
    private final byte[] header = new byte[9];
    private final byte[] message = new byte[4096];
    private int used, remaining, checksum;
    private boolean sawIdentification;
    private boolean advertisesDirectSession;

    BluetoothHandoff(Target target) {
        this.target = target;
    }

    private static int u16(byte[] b, int pos) {
        return (b[pos] & 255) << 8 | (b[pos + 1] & 255);
    }

    // RFCOMM reads can split or combine link packets, and a single iAP2 link
    // packet can carry multiple back-to-back 0x4040 control session messages.
    void accept(byte[] bytes) {
        for (byte b : bytes) {
            if (remaining == 0) {
                if (used == 0 && b != (byte) 0xff) continue;
                if (used == 1 && b != 0x5a) {
                    used = b == (byte) 0xff ? 1 : 0;
                    continue;
                }
                header[used++] = b;
                if (used != header.length) continue;
                used = 0;
                int sum = 0;
                for (byte value : header) sum += value;
                int length = u16(header, 2);
                if ((sum & 255) != 0 || length <= header.length) continue;
                remaining = length - header.length;
                checksum = 0;
                continue;
            }
            checksum += b;
            if (--remaining != 0) {
                // Buffer only 0x4040 control session payloads (which can contain
                // multiple concatenated messages such as 0x1d01 and 0x5703).
                if (used < message.length && (used < 2 || u16(message, 0) == 0x4040)) message[used] = b;
                ++used;
                continue;
            }
            if ((checksum & 255) == 0 && used >= 6 && used <= message.length) {
                dispatchControlMessages(used);
            }
            Arrays.fill(message, 0, Math.min(used, message.length), (byte) 0);
            used = 0;
        }
    }

    private void dispatchControlMessages(int total) {
        int off = 0;
        while (off + 6 <= total && u16(message, off) == 0x4040) {
            int msgLen = u16(message, off + 2);
            if (msgLen < 6 || off + msgLen > total) break;
            int msgId = u16(message, off + 4);
            if (msgId == 0x1d01) inspectIdentification(off + 6, off + msgLen);
            if (target != null && wifiType(msgId)) control(msgId, off + 6, off + msgLen);
            off += msgLen;
        }
    }

    private void inspectIdentification(int start, int end) {
        for (int p = start; p + 4 <= end; ) {
            int size = u16(message, p), type = u16(message, p + 2);
            if (size < 4 || p + size > end) return;
            int bodyLen = size - 4;
            if (type == 6 && (bodyLen & 1) == 0) {  // MessagesSentByAccessory
                sawIdentification = true;
                advertisesDirectSession = false;
                for (int i = 0; i < bodyLen; i += 2) {
                    if (u16(message, p + 4 + i) == 0x4301) {
                        advertisesDirectSession = true;
                        break;
                    }
                }
                return;
            }
            p += size;
        }
    }

    private static boolean wifiType(int id) {
        return id == 0x5701 || id == 0x5703 || id == 0x4301;
    }

    private String text(int start, int end, int maxBytes, boolean allowUnterminated) {
        if (start >= end) return null;
        int len = end - start;
        if (message[end - 1] == 0) {
            --len;
        } else if (!allowUnterminated) {
            return null;
        }
        if (len <= 0 || len > maxBytes) return null;
        for (int i = start; i < start + len; ++i) if (message[i] == 0) return null;
        try {
            return StandardCharsets.UTF_8.newDecoder().decode(ByteBuffer.wrap(message, start, len)).toString();
        } catch (CharacterCodingException malformed) {
            return null;
        }
    }

    private void control(int id, int bodyStart, int end) {
        int start = bodyStart, port = 0;
        boolean session = id == 0x4301;
        boolean wifiInfo = id == 0x5701;
        if (session) {
            // Any CarPlayStartSession supersedes an earlier deferred 0x5701/0x5703
            // join even when its announced address is unusable (e.g. IPv6-only).
            target.cancelDeferred();
            int group = 0, groupEnd = 0;
            for (int p = start; p < end; ) {
                if (end - p < 4) return;
                int size = u16(message, p), type = u16(message, p + 2);
                if (size < 4 || p + size > end) return;
                if (type == 1) {
                    if (group != 0) return;
                    group = p + 4;
                    groupEnd = p + size;
                } else if (type == 2) {
                    if (port != 0 || size != 8 || u16(message, p + 4) != 0) return;
                    port = u16(message, p + 6);
                    if (port == 0) return;
                }
                p += size;
            }
            if (group == 0) return;
            start = group;
            end = groupEnd;
        }
        String ssid = null, passphrase = null, host = null;
        int security = -1, channel = 0;
        int statusCount = 0;
        for (int p = start; p < end; ) {
            if (end - p < 4) return;
            int size = u16(message, p), type = u16(message, p + 2);
            if (size < 4 || p + size > end) return;
            if (wifiInfo && type == 0) {
                // RequestStatus in 0x5701 WiFiInformation: require exactly one 1-byte zero status.
                if (statusCount != 0 || size != 5 || (message[p + 4] & 255) != 0) return;
                ++statusCount;
            } else if (type == (session ? 0 : 1)) {
                if (ssid != null || (ssid = text(p + 4, p + size, 32, wifiInfo)) == null) return;
            } else if (type == (session ? 1 : 2)) {
                if (passphrase != null || (passphrase = text(p + 4, p + size, 63, wifiInfo)) == null) return;
            } else if (session && type == 3 && host == null) {
                String address = text(p + 4, p + size, 64, false);
                if (CarPlayRoute.ipv4(address) != null) host = address;
            } else if (type == (session ? 4 : 3)) {
                if (security != -1 || size != 5) return;
                security = message[p + 4] & 255;
            } else if (!wifiInfo && type == (session ? 2 : 4) && size == 5) {
                channel = message[p + 4] & 255;
            }
            p += size;
        }
        // 0x5701 requires a successful RequestStatus and may omit SecurityType (defaulting to WPA2);
        // both 0x5701 and 0x5703 may report WPA2 (2) or WPA3 (3) on OEM head units.
        if (wifiInfo && statusCount != 1) return;
        if (wifiInfo && security == -1) security = 2;
        if (session && (host == null || port == 0)) return;
        boolean validSec = security == 2 || (!session && security == 3);
        if (!validSec || ssid == null || ssid.isEmpty() || passphrase == null || passphrase.length() < 8) return;
        target.handoff(ssid, passphrase, session ? host : null, session ? port : 0, security,
                !session && sawIdentification && !advertisesDirectSession, channel);
    }
}
