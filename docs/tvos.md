<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Apple TV 4K on Android (experimental)

iDroid can run **AppleTV14,1 (J255AP), tvOS 27.3 build 24K312**.
The app downloads and prepares it like the other systems, no computer needed: choose
**tvOS** on the welcome screen or **Settings → Device → Apple TV 4K**. The Android screen
becomes the remote. The separate `files/tv/` home keeps the phone, tablet, Mac and watch
guests intact.

## Requirements

- Use a device that can run the [GPU host](../gpu/README.md) with its stock Vulkan driver
  and an APK that carries the Watch Metal bundle, as the standard build does. The usual
  Android child process limit adjustment applies.
- Allow 26 GB free. The download is 5.0 GB and the installed system 13.6 GB. The download
  is deleted after the installation. An OTA file already on the phone needs 21 GB.

## The firmware

Apple publishes no IPSW of this build, only the full OTA update: an encrypted Apple Archive
whose blocks are compressed with LZRaven. `fwprep install -device AppleTV14,1` reads it in
place, as it does an IPSW's images:

- `tools/fwprep/ota.go` takes the System volume's files (`AssetData/payloadv2`) and the
  device tree out of the update, and rebases the shared cache as its files are written.
- `tools/fwprep/lzraven/` decodes LZRaven. A stream has no checksum of its own. The AEA
  archive's HMACs authenticate every block before it is decoded.
- `fwprep tv-graphics` makes the guest's Metal client of the Watch one the APK carries:
  it changes the platform in the binary and `Info.plist` and renews the ad hoc signature.
  The app runs it at every boot, so the client always matches its GPU host.
  [HomeView](homeview.md) uses the same client.

To look into an update on a computer:

```sh
scripts/build-fwprep.sh host
build/host/fwprep ota OTA.aea DEST DeviceTree.j255ap.im4p
```

## Using the remote

The first boot can take a minute. The TV is landscape.
The whole screen acts as a Siri Remote indirect touchpad, including the area beside the picture,
so tvOS drives native 3D parallax, smooth focus movement, and inertial scrolling.

| Action | Touch | Keyboard or D-pad |
| --- | --- | --- |
| Move focus / parallax | Drag or flick with one finger | Arrow |
| Select | Tap with one finger | Enter or center |
| Long-press Select (edit mode, context menu) | Hold one finger | Hold Enter or center |
| Back | Two-finger tap or Android Back | Escape |
| TV button (Home) | Two-finger hold (~0.35 s, first buzz) then release, or three-/four-finger tap | Home |
| Control Center | Keep holding two fingers (~1 s, second buzz) or hold three/four fingers | Hold Home |
| Play/Pause | | Space or media Play/Pause |

**Typing in Search.** Drag one finger until the letter you want is highlighted,
lift your finger, then tap anywhere to enter it. Repeat for each letter. To
enter a number, highlight **123** and tap to switch keyboards. Tapping a letter
directly sends Select (Enter) to whatever is already highlighted.

For small text, spread two fingers to magnify the entire TV picture up to 4×.
Drag with both fingers to pan the enlarged picture. Pinch inward to fit and
recenter it. The picture moves only along edges that extend beyond the phone.
Lift both fingers before using the one-finger remote again. Zooming changes
only the view on Android, so the guest keeps its resolution and focus.

## On an external display

Connect a display over USB-C (the Android device must support video output) or cast to a
wireless one that Android offers as a second screen. The TV moves to it by itself and this
device stays the remote, with the same gestures except the two-finger zoom. It turns
upright when held so, and has buttons for Back and Home. A physical
keyboard, D-pad or controller works too. After 15 seconds without a touch this device's
screen goes dark. The remote keeps working in the dark, and any touch lights it again.

The button in the corner brings the picture back, or sends it out again. Unplugging the
display brings it back too. Keep iDroid in front: leaving the app or locking the device
ends the output. Android chooses the display's mode and scales the TV's picture to it. The
guest takes its refresh rate at boot, so connect the display before starting the TV to
use the display's rate.

Use the normal device switcher to return to another guest. Delete the TV from
Settings like any installed system.

## Installing apps and packages

Decrypted tvOS `.ipa` and `.tipa` files (including unsigned ones) can be installed from
**Settings → Apps and files → Install IPA** or by sharing/opening an `.ipa` file with iDroid. At boot,
`GuestFiles` installs the native tvOS `idroid-daemon` (`build/guest-daemon/idroid-daemon-tvos`)
and tvOS hooks (`launchdhook-idroid.dylib`, `SystemHook-idroid.dylib`), and `fwprep job`
registers `dev.idroid.daemon` with `launchd`. The daemon ad-hoc signs unsigned Mach-O binaries
in the bundle, creates its containers, and rebuilds LaunchServices so the app appears on the
Apple TV Home Screen.

Apple TV also supports the **RootHide** Irisin bootstrap (installed and managed from
**Settings → Device → Apple TV 4K → Package environment** while the guest is running).

## Limits

Use hardware rendering. Apple Account services, protected video,
Siri and HDMI mode switching are outside this experiment.
