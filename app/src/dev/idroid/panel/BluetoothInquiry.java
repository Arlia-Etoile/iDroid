// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.net.MacAddress;
import android.os.Build;
import android.os.SystemClock;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;
import android.util.Log;

import java.io.FileDescriptor;
import java.io.IOException;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.Map;

/** A single foreground BR/EDR inquiry, scoped to the guest's open socket. */
final class BluetoothInquiry extends BroadcastReceiver {
    private static final String TAG = "iDroidBluetooth";

    // ACTION_FOUND carries the class, but Android may resolve the name later.
    private static final class Sighting {
        int cod = -1;  // absent, distinct from an all-zero 24-bit Class of Device
        int rssi;  // zero, as for an active output, until Android supplies a measurement

        void updateClass(BluetoothClass cls) {
            if (cls == null) return;
            int value = deviceClass(cls);
            // A zero class can be resolved later. Never lose a known class to it.
            if (cod < 0 || value != 0) cod = value;
        }
    }

    private final FileDescriptor fd;
    private final BluetoothDiscovery.AudioPeers<BluetoothDevice> audio;
    private final Map<BluetoothDevice, Sighting> found = new HashMap<>();
    private final boolean observeAccessory;
    private BluetoothDevice output;
    private Map<BluetoothDevice, byte[]> deferred;
    private volatile boolean routePending;
    private volatile boolean started, stopped, finished;
    private volatile int broadcasts, classic, missingRssi, forwarded;

    private BluetoothInquiry(FileDescriptor fd, BluetoothDiscovery.AudioPeers<BluetoothDevice> audio,
                             boolean observeAccessory, boolean checkRoute, BluetoothDevice output) {
        this.fd = fd;
        this.audio = audio;
        this.observeAccessory = observeAccessory;
        this.output = output;
        routePending = checkRoute;
        if (checkRoute && output == null) deferred = new LinkedHashMap<>();
    }

    // Visibility and a new outgoing bond still require an idle adapter.
    static boolean idle(Context context, BluetoothAdapter adapter) {
        if (!adapter.isEnabled()
                || adapter.getProfileConnectionState(BluetoothProfile.A2DP) != BluetoothProfile.STATE_DISCONNECTED
                || adapter.getProfileConnectionState(BluetoothProfile.HEADSET) != BluetoothProfile.STATE_DISCONNECTED)
            return false;
        BluetoothManager manager = context.getSystemService(BluetoothManager.class);
        if (manager == null || !manager.getConnectedDevices(BluetoothProfile.GATT).isEmpty()
                || !manager.getConnectedDevices(BluetoothProfile.GATT_SERVER).isEmpty()) return false;
        if (Build.VERSION.SDK_INT >= 37) {
            for (BluetoothDevice device : adapter.getBondedDevices()) {
                if (device.isConnected(BluetoothDevice.TRANSPORT_BREDR)
                        || device.isConnected(BluetoothDevice.TRANSPORT_LE)) return false;
            }
        }
        return !adapter.isDiscovering();
    }

    // A watch can hold a Classic HID link and phone sync a GATT connection
    // throughout the day. Neither tells us that the user is on a call.
    private static String blocked(Context context, BluetoothAdapter adapter) {
        if (!adapter.isEnabled()) return "adapter off";
        if (adapter.isDiscovering()) return "already discovering";
        AudioManager audio = context.getSystemService(AudioManager.class);
        if (audio == null) return "audio service unavailable";
        if (audio.getMode() != AudioManager.MODE_NORMAL) return "call or communication";
        int headset = adapter.getProfileConnectionState(BluetoothProfile.HEADSET);
        int media = adapter.getProfileConnectionState(BluetoothProfile.A2DP);
        if (transitioning(headset) || transitioning(media)) return "audio profile changing";
        if (audio.isMusicActive()) {
            if (media == BluetoothProfile.STATE_CONNECTED) return "Bluetooth playback";
            for (AudioDeviceInfo out : audio.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
                if (out.getType() == AudioDeviceInfo.TYPE_BLE_HEADSET
                        || out.getType() == AudioDeviceInfo.TYPE_BLE_SPEAKER
                        || out.getType() == AudioDeviceInfo.TYPE_HEARING_AID) return "Bluetooth playback";
            }
        }
        return null;
    }

    private static boolean transitioning(int state) {
        return state == BluetoothProfile.STATE_CONNECTING || state == BluetoothProfile.STATE_DISCONNECTING;
    }

    private static String skipped(String reason) {
        Log.i(TAG, "Classic discovery skipped: " + reason);
        return reason;
    }

    // A null result means Android accepted this inquiry, even when it found no peers.
    static String scan(Context context, StructPollfd[] fds, BluetoothDiscovery inquiry,
                       BluetoothPairing pairing, long requested) throws ErrnoException {
        BluetoothAdapter adapter = BluetoothLink.adapter(context);
        if (adapter == null) return skipped("adapter unavailable");
        BluetoothDiscovery.AudioPeers<BluetoothDevice> audio = pairing.audio;
        boolean observeAccessory = Build.VERSION.SDK_INT >= 36 && Kernel.carPlayBluetooth();
        boolean checkRoute = Build.VERSION.SDK_INT >= 37
                && adapter.getProfileConnectionState(BluetoothProfile.A2DP) == BluetoothProfile.STATE_CONNECTED;
        BluetoothDevice output = checkRoute ? BluetoothOutput.active(context, adapter) : null;
        BluetoothInquiry receiver = new BluetoothInquiry(fds[0].fd, audio, observeAccessory, checkRoute, output);
        IntentFilter filter = new IntentFilter(BluetoothDevice.ACTION_FOUND);
        filter.addAction(BluetoothDevice.ACTION_NAME_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_CLASS_CHANGED);
        filter.addAction(BluetoothDevice.ACTION_ACL_CONNECTED);
        filter.addAction(BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED);
        filter.addAction(BluetoothAdapter.ACTION_DISCOVERY_FINISHED);
        filter.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        // The Bluetooth service can run outside the system UID. Require the
        // sender (not the panel) to hold the platform Bluetooth permission.
        context.registerReceiver(receiver, filter, Manifest.permission.BLUETOOTH_PRIVILEGED, null,
                Build.VERSION.SDK_INT >= 33 ? Context.RECEIVER_EXPORTED : 0);
        boolean accepted = false;
        try {
            String reason = blocked(context, adapter);
            if (reason == null) {
                if (receiver.stopped || Os.poll(fds, 0) != 0) reason = "cancelled";
                else {
                    reason = inquiry.startFailure(SystemClock.elapsedRealtime(), adapter::startDiscovery);
                    accepted = reason == null;
                    receiver.started = accepted;
                }
            }
            if (reason != null) skipped(reason);
            // Neither a pending route nor a CarPlay listener delays the radio start.
            if (observeAccessory || checkRoute) receiver.awaitReports(context, fds, adapter, pairing, requested);
            else if (receiver.started) Os.poll(fds, BluetoothDiscovery.SCAN_MS);
            return reason;
        } finally {
            receiver.stopped = true;
            try {
                context.unregisterReceiver(receiver);
            } catch (IllegalArgumentException ignored) {
                // Already unregistered during teardown; still stop any active discovery below.
            } finally {
                receiver.cancelRadio(adapter);
                if (accepted) receiver.logResults();
            }
        }
    }

    private void cancelRadio(BluetoothAdapter adapter) {
        if (!started) return;
        started = false;
        if (!finished) adapter.cancelDiscovery();
    }

    private void logResults() {
        Log.i(TAG, "Classic discovery: found=" + broadcasts + " classic=" + classic
                + " missingRssi=" + missingRssi + " forwarded=" + forwarded);
    }

    private static boolean write(StructPollfd[] fds, byte[] record) throws ErrnoException {
        try {
            return Os.poll(fds, 0) == 0 && Os.write(fds[0].fd, record, 0, record.length) == record.length;
        } catch (IOException ignored) {
            return false;
        }
    }

    // On the main thread. A connected profile can precede the audio port
    // or its encryption status. Until we know the address, hold one complete
    // report per sighting (bounded by found) so a route cannot authorize a bond.
    private synchronized boolean reserve(BluetoothDevice device, byte[] packet) {
        if (device.equals(output)) return true;
        if (deferred == null) return false;
        deferred.put(device, packet);
        return true;
    }

    private synchronized void recordRadioDelivery(BluetoothDevice device, byte[] packet) {
        ++forwarded;
        audio.report(packet, device, SystemClock.elapsedRealtime());
    }

    // The worker takes ownership of the queued reports and reserves the
    // resolved address atomically with respect to later radio callbacks.
    private void reportOutput(Context context, StructPollfd[] fds, BluetoothAdapter adapter) throws ErrnoException {
        BluetoothDevice current = BluetoothOutput.active(context, adapter);
        Map<BluetoothDevice, byte[]> waiting;
        synchronized (this) {
            waiting = deferred;
            deferred = null;
            if (output == null) output = current;
        }
        if (current != null && current.equals(output)) writeOutput(fds, current);
        if (waiting == null) return;
        for (Map.Entry<BluetoothDevice, byte[]> entry : waiting.entrySet()) {
            if (!entry.getKey().equals(current) && write(fds, entry.getValue()))
                recordRadioDelivery(entry.getKey(), entry.getValue());
        }
    }

    private void writeOutput(StructPollfd[] fds, BluetoothDevice current) throws ErrnoException {
        BluetoothClass cls = current.getBluetoothClass();
        if (cls == null || cls.getMajorDeviceClass() != BluetoothClass.Device.Major.AUDIO_VIDEO) return;
        byte[] record = BluetoothDiscovery.accessory(MacAddress.fromString(current.getAddress()).toByteArray(),
                deviceClass(cls), 0, current.getName());
        if (record != null && write(fds, record)) {
            audio.route(record, SystemClock.elapsedRealtime());
            Log.i(TAG, "Active A2DP route forwarded");
        }
    }

    private void awaitReports(Context context, StructPollfd[] fds, BluetoothAdapter adapter, BluetoothPairing pairing,
                              long requested) throws ErrnoException {
        long showAt = SystemClock.elapsedRealtime() + 1280;
        for (;;) {
            if (stopped) cancelRadio(adapter);
            long now = SystemClock.elapsedRealtime();
            int wait = BluetoothDiscovery.accessoryWait(requested, now);
            if (wait == 0) return;
            if (routePending && now >= showAt) {
                reportOutput(context, fds, adapter);
                routePending = false;
            }
            if (!observeAccessory && !routePending && !started) return;
            // CarPlay's interval starts before the panel's debounce. Sending
            // the candidate ends this worker, so resolve the headset first.
            if (observeAccessory && !routePending && now - requested >= 1280) {
                BluetoothCarPlay.Candidate candidate = pairing.carCandidate();
                if (candidate != null) {
                    if (write(fds, candidate.record)) candidate.reported();
                    return;
                }
            }
            if (Os.poll(fds, wait) != 0) return;
        }
    }

    static int deviceClass(BluetoothClass cls) {
        int cod = cls.getDeviceClass();
        for (int bit = 1 << 13; bit < 1 << 24; bit <<= 1)
            if (cls.hasService(bit)) cod |= bit;
        return cod;
    }

    @Override public void onReceive(Context context, Intent intent) {
        if (stopped) return;
        String action = intent.getAction();
        try {
            // A background LE reconnect can arrive during the short Settings
            // inquiry. A new Classic connection still takes precedence.
            if (BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)
                    && intent.getIntExtra(BluetoothDevice.EXTRA_TRANSPORT, BluetoothDevice.TRANSPORT_AUTO)
                    == BluetoothDevice.TRANSPORT_LE) return;
            if (BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED.equals(action)) {
                int state = intent.getIntExtra(BluetoothAdapter.EXTRA_CONNECTION_STATE, -1);
                if (state == BluetoothAdapter.STATE_DISCONNECTED || state == BluetoothAdapter.STATE_DISCONNECTING)
                    return;
                BluetoothDevice peer = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
                if (peer != null && (peer.getType() == BluetoothDevice.DEVICE_TYPE_LE
                        || (Build.VERSION.SDK_INT >= 37 && peer.isConnected(BluetoothDevice.TRANSPORT_LE)
                        && !peer.isConnected(BluetoothDevice.TRANSPORT_BREDR)))) return;
            }
            if (BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(action)
                    || BluetoothDevice.ACTION_ACL_CONNECTED.equals(action)
                    || BluetoothAdapter.ACTION_CONNECTION_STATE_CHANGED.equals(action)
                    || BluetoothAdapter.ACTION_STATE_CHANGED.equals(action)) {
                finished = BluetoothAdapter.ACTION_DISCOVERY_FINISHED.equals(action);
                stopped = true;
                if ((!observeAccessory && !routePending) || BluetoothAdapter.ACTION_STATE_CHANGED.equals(action))
                    Os.shutdown(fd, OsConstants.SHUT_RDWR);
                return;
            }
            if (!started) return;
            BluetoothDevice device = intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE);
            if (device == null) return;
            Sighting seen = found.get(device);
            if (BluetoothDevice.ACTION_FOUND.equals(action)) {
                ++broadcasts;
                // API 36.1+ reports the transport of this sighting.
                // Older versions only expose the remote's supported transports.
                int type = intent.getIntExtra(BluetoothDevice.EXTRA_DISCOVERY_RESULT_TYPE,
                        BluetoothDevice.DEVICE_TYPE_UNKNOWN);
                if (type == BluetoothDevice.DEVICE_TYPE_UNKNOWN) type = device.getType();
                if (type != BluetoothDevice.DEVICE_TYPE_CLASSIC && type != BluetoothDevice.DEVICE_TYPE_DUAL) return;
                ++classic;
                // EXTRA_RSSI is optional. A malformed or out-of-range measurement
                // is still invalid, and a later omission must not erase a real one.
                boolean measured = intent.hasExtra(BluetoothDevice.EXTRA_RSSI);
                int signal = measured ? intent.getShortExtra(BluetoothDevice.EXTRA_RSSI, Short.MIN_VALUE) : 0;
                if (signal < -127 || signal > 20) return;
                if (!measured) ++missingRssi;
                if (seen == null) {
                    // A null entry marks a result already sent or reserved.
                    if (found.containsKey(device) || found.size() >= 255) return;
                    seen = new Sighting();
                    found.put(device, seen);
                }
                if (measured) seen.rssi = signal;
            }
            if (seen == null) return;
            seen.updateClass(intent.getParcelableExtra(BluetoothDevice.EXTRA_CLASS));
            if (seen.cod <= 0) seen.updateClass(device.getBluetoothClass());
            if (seen.cod < 0) return;
            String name = intent.getStringExtra(BluetoothDevice.EXTRA_NAME);
            if (name == null) name = device.getName();
            if (name == null) return;
            byte[] packet = BluetoothDiscovery.accessory(MacAddress.fromString(device.getAddress()).toByteArray(),
                    seen.cod, seen.rssi, name);
            if (packet != null && !stopped) {
                if (!reserve(device, packet)) {
                    if (Os.write(fd, packet, 0, packet.length) != packet.length) return;
                    recordRadioDelivery(device, packet);
                }
                found.put(device, null);
            }
        } catch (ErrnoException | IOException | RuntimeException ignored) {
            // Permission revoked, late callback or full socket. Never log the device.
        }
    }
}
