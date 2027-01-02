# Known issues

Read this before reporting. Please don't open a new issue for what is listed here; if you have
something new about one, add it with your logs to the issue named.

This page describes v0.15.2 (2027-01-01). Install the
[latest release](https://github.com/tiann/iDroid/releases/latest) first: it installs over any
release from v0.2 on and keeps the iOS system. What each release fixed is in
[its notes](https://github.com/tiann/iDroid/releases).

## What a device needs

The first-run guide checks these. A red item showing that a device lacks a documented requirement
needs no issue. If a check itself fails unexpectedly on supported hardware, report that failure
with its logs.

| Requirement | Notes |
| --- | --- |
| LSE atomics | Older cores such as Cortex-A73/A53 (the Snapdragon 685's) lack them and are refused (#17). iDroid can replace these instructions since v0.15.0 (#6232), but iOS also needs FP16, which those cores lack too, and no phone without LSE has run it yet. |
| Linux 5.13 or later, or a 5.10 kernel with the PAC key-control prctl backported (e.g. Android 5.10 GKI). Linux 4.14+ where the processor has no PAuth | Only a system update from the maker can bring a newer kernel; an app cannot (#33). |
| 6 GB of memory (8 GB recommended) | Devices with 4 GB or less are not supported: iOS runs ~100 processes whose unswappable kernel page tables, DMA-BUFs and GPU memory trigger Android's low-memory killer on 4 GB devices even with swap or memory expansion enabled. On 6 GB devices, turning on memory expansion if available can still help. |
| 50 GB of free storage | For the iPhone. Less with an IPSW file already on the phone, and 24 to 65 GB for the [other systems](README.md#supported-systems). |
| Android 11 or later, and a supported GPU | See below. |

## GPU

A device whose GPU cannot draw for iOS is not supported: the setup guide goes no further than
its check of the device, where the "Graphics" item says so. CPU rendering can be chosen there. It
is slow: animations and scrolling stutter, and some screens and apps do not draw correctly. That
is expected, and reports of it are not looked into.

Android 10 is among those devices: the GPU host and its Vulkan library need Android 11 or
later, independent of the Linux kernel version.

[GPU support (#517)](https://github.com/tiann/iDroid/discussions/517) lists each GPU, its state
and the issue that follows it. To ask for a GPU, give that issue a 👍, or comment in #517 if the
GPU is not there, rather than opening an issue.

| GPU | State |
| --- | --- |
| Adreno | Mostly supported; the test phone has an Adreno 840. The Adreno 730 and 740 (Snapdragon 8 Gen 1 and Gen 2), whose Qualcomm drivers are below the floor, draw through Mesa's Turnip, which the package carries ([docs/gpu/adreno-740-turnip.md](docs/gpu/adreno-740-turnip.md)), and so do many 6xx. |
| Mali | Supported on most GPUs from the Mali-G615 on. It has been tested on the Mali-G715 (Pixel 9a and Pixel 9 Pro XL), G2 Ultra NX (Dimensity 9600 Pro), G925-Immortalis (Xiaomi 15S Pro) and G615 MC6 (motorola edge 60 pro). Where the phone's own driver is below the floor, Auto falls back to Mesa's PanVK, which the package carries ([docs/gpu/mali-panvk.md](docs/gpu/mali-panvk.md)). The G52 and G76 are refused with both drivers. Tracked in #28. |
| PowerVR | Supported on the C-Series (driver 26.1, tested on the Pixel 11 Pro XL) and the D-Series (driver 26.1, tested on the Pixel 10 Pro, [docs/gpu/powervr.md](docs/gpu/powervr.md)). Tracked in #16. |
| Xclipse | Draws according to users' reports, often slowly; not tested by the project. Tracked in #464. |
| Maleoon | The 920 (Kirin T92) is supported with driver `0xfc9172c4` (#3440). Others are refused for now. Tracked in #622. |

What is known to draw wrong, crash or run slowly:

- **Adreno 650 and 660** (Snapdragon 865, 870 and 888): icons were torn or flickered from v0.13.0
  to v0.15.1. v0.15.2 fixes it on a Snapdragon 870 (#6308); the 865 and the 888 have not been tried.
  If it stays there, **Safe (No UBWC)** or the other GPU driver (see below) has helped some people,
  and a report with the logs helps.
- **Adreno 710**: black flicker, damaged icons and a low frame rate (#5873, #3862).
- **Other Adreno with flicker or black blocks**: try the other choice in **Settings → Display and
  graphics → GPU Driver**, and with Turnip, **Turnip GPU Mode → Safe (No UBWC)**. If it stays,
  open an issue with the logs.
- **Mali through PanVK** can draw wrong, such as glass in red or magenta, and is slow on some
  phones (#4146, #4129, #6206).
- **Mali-G615**: killing an app in iOS's app switcher can restart iOS, because the driver lacks
  `dualSrcBlend`, which a pipeline of `backboardd` needs (#472).
- **Mali-G720** on the Dimensity 8400 and 8500 (MT6899): below the full frame rate (#4119).
- **Mali-G78**: with Auto, the Galaxy S21 FE can stop at the Apple logo (#6028). Choose PanVK.
- **Dimensity 9500** (Mali-G1 Ultra): some 2D games freeze after a while (#6329).
- **PowerVR**: a screen opened for the first time can stall while the driver compiles its
  pipelines; the next time it does not (#16). The Pixel 10 Pro's launch firmware has a driver that
  crashes (#5814): update Android.
- **PowerVR BXM-8-256** (Dimensity 930, 7025 and 7060): the driver crashes, or iOS stays on the
  Apple logo (#4765, #2986).

One PowerVR D-Series limitation is known and accepted (#663): a shader that takes a derivative
(or an implicit texture LOD) of a color it fetched from the framebuffer can draw a wrong pixel
along a triangle's edge. Such a device reports `shaderTileImageReadFromHelperInvocation` false,
so the on-chip tile read (`VK_EXT_shader_tile_image`) returns Vulkan's *poison* in an edge's
helper lane, where the slower sampled path would read the correct texel. A plain
`[[color(n)]]` fetch that does not feed a derivative is unaffected; the fault needs that
narrow shader shape and a triangle edge in the same pixel.

## Phones people have reported on

Which phones run iDroid is not a list the project keeps; what exists is the reports people
wrote. These are the ones that named a problem on a particular phone, with the version they
were made on. Each issue says what happened, and its later comments say whether a later
version changed it: a closed issue is not by itself a fix.

| Phone | Processor, GPU | Android | Reported on | What was reported |
| --- | --- | --- | --- | --- |
| Samsung Galaxy S21 FE 5G (`SM-G990E`) | Exynos 2100, Mali-G78 MC14 | | v0.11.0 | PanVK does not boot at all; the driver is refused ([#4145](https://github.com/tiann/iDroid/issues/4145)) |
| Redmi K50 Pro | Dimensity 9000 | 14 | v0.5 | iOS does not boot: 25 guest processes hit a guest breakpoint ([#885](https://github.com/tiann/iDroid/issues/885)) |
| HUAWEI Pura 80 | Kirin 9010s, Maleoon 920C | 12 | v0.11.0 | the launch fails ([#3794](https://github.com/tiann/iDroid/issues/3794)) |
| Xiaomi POCO X6 Pro (`duchamp`) | Dimensity 8300 Ultra, Mali-G615 MC6 | | v0.10-193 | high memory use ([#3457](https://github.com/tiann/iDroid/issues/3457)) |
| Redmi Note 15 5G | Snapdragon 6 Gen 3 (`SM6475`), Adreno 710 | | v0.9 | stalls of one to two seconds at 2 to 5 FPS, and black bars ([#2263](https://github.com/tiann/iDroid/issues/2263)) |
| Samsung Galaxy S25 FE (`SM-S731B`) | Exynos 2400, Xclipse 940 | | v0.9 | GPU-bound below 120 Hz ([#2518](https://github.com/tiann/iDroid/issues/2518)) |
| HONOR Magic5 Pro (`PGT-AN20`) | Snapdragon 8 Gen 2, Adreno 740 | | v0.9-238 | camera preview turns black and video plays with no image ([#2866](https://github.com/tiann/iDroid/issues/2866)) |

A phone that is not here is a phone nobody has written down yet, not a phone that fails. New
reports are in the [issue search](https://github.com/tiann/iDroid/issues?q=is%3Aissue+device),
which is the live list; the table is only a quick look at what it has held. To add yours, open
a bug report with the logs and fill in the template's phone, processor and Android version.

## A start that stays on the Apple logo

On the test phone (Adreno 840), preparing the firmware takes about two minutes after the download,
and the first boot reaches the Home Screen in about 40 seconds; later boots take under a minute. A
first boot still short of the Home Screen after several minutes is stuck, not loading: report it
with the logs. [iOS does not start or closes](https://idroid.run/docs/startup/) says what to try
first.

A system that v0.1 prepared does not get the later fixes. Only in that case, uninstall iDroid and
set it up again; this deletes everything in iOS.

## iOS's whole screen freezes

Reported on phones with a Snapdragon 8 Elite or 8 Elite Gen 5
([#5284](https://github.com/tiann/iDroid/issues/5284),
[#5452](https://github.com/tiann/iDroid/issues/5452)). v0.14.1 fixed one way it could happen
(#5853) and v0.15.0 two more (#5574, #5622), but whether they are the cause there is not known. If
it still happens, share the logs before you restart iOS, and say what you were doing.

## iOS 18.6.2

It is newer here than iOS 27.2.1 and less complete:

- Bluetooth, CarPlay, the Apple Watch link, AirDrop to Quick Share, the Dynamic Island and
  other screen sizes than the iPhone 14's are made for iOS 27.2.1 and not offered.
- The Weather widget can stay at "Weather Unavailable".
- iOS restarted itself once, minutes into a first boot, for a reason not found.
- It is not faster everywhere: a phone that holds its full frame rate with 27.2.1 shows no
  difference.

## Apple Account sign-in fails

Signing in to an Apple Account can stop with a "Verification Failed" alert, before the password is
entered or after it, and has no fix yet:
[#2377](https://github.com/tiann/iDroid/issues/2377) holds what has been traced so far. Where the
sign-in gets past the two-factor code and then ends with `ICLOUD_UNSUPPORTED_DEVICE`, see
[#5670](https://github.com/tiann/iDroid/issues/5670). `akd`, the daemon behind the alert, writes
its reason to iOS's unified log, which the shared logs do not carry; to capture that log, see
[Capturing a system daemon's unified log](docs/development.md#capturing-a-system-daemons-unified-log-akd-authkit).
Ref-key creation is refused for any key type other than `0` (`kernel/aks.h:672`), and that refusal
is a limit of this environment rather than the whole of the failure; see
[this capture](https://github.com/tiann/iDroid/issues/2377#issuecomment-8274933278).
Add findings to those issues rather than opening a new one, and remove your Apple Account's email,
tokens and serials from anything you post.

## iCloud Drive does not work

With an Apple Account signed in, Files shows "Content Unavailable" for iCloud Drive. Its service
also tried to start again and again, which made the phone hot. v0.15.0 stops that on the iPhone,
but not yet on the iPad (#6249).

## Apps from the App Store close at once

Apps downloaded from the App Store are encrypted for Apple's devices, and iDroid does not decrypt
them. `ikernel.log` then says that the app `is still encrypted by the App Store`. Only
[unencrypted builds](https://idroid.run/install-ipa/) run.

## Remote notifications from other apps do not arrive

iOS's own notifications work: a timer, an alarm or a reminder shows its alert, and stays in
Notification Center. A notification another app's server sends does not arrive while the app is
in the background. Those are delivered through Apple's push service, which asks a device for a
certificate only Apple issues, to a device it has activated; this one has no such identity to
present, so `apsd` has nothing to register with. An app's own banner while it is open in front
is all that arrives, and it is not kept. A notification an app schedules on the device itself
needs no push service; this is about the ones a server sends. Android's notifications are
unaffected: they show in Android's own shade, over iOS as anywhere else. Carrying them into iOS
is not planned ([#3826](https://github.com/tiann/iDroid/issues/3826)).

## Network

- **No network in some apps, or in all of iOS**:
  [#210](https://github.com/tiann/iDroid/issues/210). Add the result of the network check in
  **Settings → Feedback and diagnostics** and your logs there.
- **No cellular service.** iOS has no cellular modem. It can still use Android's
  Internet connection (#96). Try loading a page in Safari. **Mobile signal** in the app's
  Settings → Hardware and permissions (off at first) shows the phone's own signal in iOS's
  status bar, for display only.

## Wi-Fi shows “Android Wi-Fi” or nearby networks are missing

iDroid shares Android's Wi-Fi state with iOS ([#235](https://github.com/tiann/iDroid/pull/235)).
If you see “Android Wi-Fi” instead of the network name, check that iDroid has precise
location access in Android Settings. With only approximate location access, Android
can hide the network name and scan results.
If macOS still shows only the connected network with v0.14.0 or later and the permission granted,
add your logs to [#3806](https://github.com/tiann/iDroid/issues/3806).

## Android's navigation gestures get in the way

Android can take iOS's swipe up from the bottom and its swipes down from the top
([#87](https://github.com/tiann/iDroid/issues/87)). **Settings → Navigation and input** has what
helps: the floating button, the Android navigation bar, room for Android's gestures, and pinning
the screen.

Android's Back, as a button or as a swipe from the right edge, goes to the Home Screen. A swipe
that an iOS app takes from the right edge itself (Safari's forward) does not reach it then; turn
off **Right-edge back gesture goes Home** to give those swipes to the iPhone.

## Bluetooth stays off in macOS

iDroid does not start its Bluetooth bridge for macOS. Granting Nearby devices access on
Android won't turn on Bluetooth in macOS ([#1453](https://github.com/tiann/iDroid/issues/1453#issuecomment-7873171247)).

The Bluetooth bridge is available to iPhone guests outside Safe Mode on Android 12
or later with Bluetooth LE. To pair headphones, put them in pairing mode. In iOS,
open **Settings → Bluetooth** and turn Bluetooth on. Allow Nearby devices access
when Android asks.

## Wine shared page on macOS

Wine needs a fixed mapping at `0x7ffe0000` for its shared user data
([#5390](https://github.com/tiann/iDroid/issues/5390)). An ordinary arm64
executable reserves the first 4 GiB with `__PAGEZERO`, which covers that address.
The [mapping test](tests/abi/vmfixed.c) gets `KERN_INVALID_ADDRESS` with this
layout on native Apple silicon macOS too.

Since v0.15.0, iDroid supports fixed mappings in the gap left by a macOS executable with
an explicit smaller `__PAGEZERO` and `__TEXT` at or above 4 GiB. This requires
the host range from 1 GiB to 4 GiB to be free at startup. If it is occupied,
iDroid keeps the 4 GiB minimum. Check `TASK_VM_INFO.min_address` in the
loader process. A successful mapping at another address cannot satisfy Wine.

## The signing key

The project's signing key stays private: any APK signed with it installs as an update over the
official app. Sign your own builds with your own key and package name
([TRADEMARKS.md](TRADEMARKS.md)); the official app's logs need no rebuild (#57).

## How to report

Right after the problem, before reopening the app (each boot overwrites the log), long-press
iDroid's icon → **Settings** → **Feedback and diagnostics** → **Share logs**. Attach the ZIP to a
[bug report](https://github.com/tiann/iDroid/issues/new/choose). A report without logs is closed
at once; reply to it with them and it is reopened.
