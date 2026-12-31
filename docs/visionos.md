<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# visionOS on one display (experimental)

Choose **visionOS** on iDroid's welcome screen or **Settings → Device →
Apple Vision Pro**. The guest runs on one fixed 1920 × 1080 display. A phone
or tablet's touchscreen or a mouse controls the guest. The iPhone remains
the default. Each system has its own apps and data.

## Requirements

* This targets the first Apple Vision Pro, **RealityDevice14,1 (N301AP,
  T8112), visionOS 27.2.1 (24N124)**. Use hardware rendering. The guest
  needs the Vulkan driver to draw the entire scene.
* On the Nothing Phone (3a) Pro tested here (Android 16, SM7635, Adreno
  810), the system driver passed the probe but stalled on the first
  layered frame. To reproduce the working configuration, open iDroid
  **Settings → Display and graphics → GPU Driver**, select **Turnip**
  with **Safe (No UBWC)** and restart the guest. The driver preference
  also applies to other guests. Auto uses iDroid's usual driver order.
* Allow **45 GB free** for the download and installation. iDroid downloads
  about 12.3 GB from Apple's servers. With a matching restore image already
  on the phone, allow 32.7 GB free in addition to the IPSW.
* The [normal build](building.md) includes the visionOS adapter when it
  packages the iOS Metal bundle. The Android NDK needs Clang and
  `ld64.lld` with xros support (r29 tested).

## Using it

The first boot migrates the Data volume and builds graphics pipelines.
Wait for the icons. On a clean Data volume the launcher has one page with ten
apps and three folders, Tools, More and Media. This keeps the installed apps
reachable with one pointer, since a horizontal swipe on Home can select an
icon. Existing launcher preferences take precedence.

* Tap or left-click an icon. A short delay lets the simulated gaze settle
  before the pinch. Drag a list or use the mouse wheel over it. Android
  keeps its cursor so you can also click the controls beside the guest.
* The four buttons at the side open Home, toggle reading zoom, rotate
  the Android display and toggle a compact keyboard. Two fingers zoom or pan
  the viewport. The guest stays at 1920 × 1080. Reading zoom is 1.5× in
  landscape and 2× in portrait.
* Tap a text field for the guest keyboard. Use the fit view to see all keys.
  Aim for the key centers. Rapid taps are queued up to four deep, and fast
  typing may still miss keys. For faster typing, focus the field and tap the
  keyboard button. The compact keys send USB HID strokes to the guest using
  an available hardware keyboard slot. Labels follow US QWERTY. The guest
  controls the active input language, capitalization and text selection.
  The first keys wait briefly for visionOS to switch keyboards. Wait for
  the text to appear before closing the panel. Tap the button again or
  press Android Back to disconnect and discard any keys still waiting.
  An external keyboard takes priority when all slots are in use.
* To close a window, tap just to the left of the bar below it. To return
  from a Home folder, tap a blurred app icon outside it. If a press enters
  Home editing mode, tap Done above the icons before selecting an app.
* To verify input, open **Settings → General → About**. Check the guest
  version and model, scroll down, reverse the scroll and use the in-window
  back arrow. Return Home, then open another app. A visible Android surface
  or a running launcher process alone does not verify guest interaction.

## How the port fits together

`ikernel` provides the kernel interfaces and a virtual digitizer.
SurfBoard, RealityChrome and RealityLauncher draw the scene through
Metal and the Android Vulkan backend. The guest lives in `files/vision/`,
including its own `ikernel.log` and `gpu-host.log`.

* `tools/fwprep` selects the customer System volume and N301AP device tree.
  It verifies the System version, shared-cache UUID and expected patch sites,
  supplies the display endpoint, enables the mono compositor and prepares
  the launchd jobs. SurfBoard, backboardd, wakeboardd and polarisd are needed.
  Startup checks the current registry and launchd versions again on upgrade.
* The graphics client uses an arm64e extension built from
  `gpu/bundle/compat/vision-tiles.c`. The mono path shares textures across
  guest processes, limits concurrent shader compilation and uses the display
  relay. `wakeboardd` publishes the current IOSurface ID in shared memory.
  The panel listener in `backboardd` maps it locally for copied frames
  and for screenshot clients even when Vulkan presents directly. The
  Android panel opts out of those direct-display copies with `IDNP`.
* Android translates the visible viewport to normalized display coordinates.
  The IDTC hover phase changes the aim with no contact. A tap then drives
  the guest's simulated pinch. A small horizontal correction in the lower
  third approximates the nearer keyboard plane. The fixed view cannot
  infer the depth of an arbitrary window. A wheel step or quick drag spreads motion
  over multiple frames. A disconnect, rotation or Home press cancels pending
  gestures. The [link](contracts/links.md) and [GPU](contracts/gpu.md)
  contracts describe the wire changes.
* The optional key panel uses the existing IDKB and IDKK messages.
  Press and release are enqueued together, including the Shift modifier.
  A short FIFO paces initial and burst input. Queued keys expire with
  the current connection or focus. No Android text field,
  clipboard access or input method permission is needed.
* The boot overlay waits for a frame from this boot, either on the GPU
  layer or copied over the panel link, and for the launcher to start.
  On resume the first Vulkan frame redraws the panel even if the layout
  was already complete at the same size.
  If the launcher marker is missing, the overlay fades 30 seconds after
  the first frame. A delayed Home request can wake the launcher once per
  cold boot if Chrome is up but the launcher has yet to start.

This is a fixed-view experiment. There is no stereoscopic passthrough,
head or hand tracking, or guest audio driver in this mode. The tile adapter
covers the selector needed to open the UI. General tile shading, complex 3D
materials and video effects remain incomplete. Some windows or effects may
draw black. Online services, sign-in, purchases and third-party apps are
outside the verified path.

The port uses work by Dennis Aleynikov (dangerceo) in
[tiann/iDroid#3576](https://github.com/tiann/iDroid/pull/3576), including
24N124 display and input findings. See the individual source and GPU patch
notices. Keep firmware, derived files, logs and screenshots out of Git.
