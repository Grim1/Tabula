# Tabula

<img src="docs/icon.png" width="96" align="right" alt="Tabula icon">

*Tabula* (Latin: writing tablet). Use an Android tablet (built for a Galaxy Tab S8+ with S Pen) as an extra PC screen **and** a pressure-sensitive
pen tablet over USB. Every part is our own code. The only outside pieces are Windows' and Android's built-in
APIs and `adb`.

```
 Windows PC (host/)                                              Tablet (android/)
 ┌──────────────────────────────────────────────┐   USB / adb   ┌────────────────────────────────┐
 │ Desktop Duplication ─► D3D11 video processor │   reverse     │ MediaCodec (HW decode) ─►      │
 │ (BGRA, GPU)            (BGRA→NV12, scaling)  │   TCP 47800   │ SurfaceView (120 Hz)           │
 │        └──────► NVENC via Media Foundation ──┼──────────────►│ + cursor overlay               │
 │                 (H.264/HEVC, low-latency CBR)│               │                                │
 │ InjectSyntheticPointerInput (PT_PEN/TOUCH) ◄─┼───────────────┤ S Pen + touch MotionEvents     │
 │ pressure, tilt, barrel, eraser, multitouch   │               │ (unbuffered, full sample rate) │
 └──────────────────────────────────────────────┘               └────────────────────────────────┘
```

Everything stays on the GPU from capture to encoder: no CPU copies of frames.
The wire protocol is documented in [PROTOCOL.md](PROTOCOL.md).

## Status (2026-11-30)

| Piece | State |
|---|---|
| Android client: connect, HW decode H.264/HEVC, fullscreen, 120 Hz | ✅ tested on the Tab S8+ |
| Host: capture → NV12 → NVENC (RTX 5070 Ti) → USB | ✅ tested, about 3–5 ms network RTT over adb |
| Pen → Windows Ink (hover, contact, pressure 0–1024, tilt, lift, leave) | ✅ verified end to end with simulated S Pen events |
| Touch → Windows multitouch, palm rejection while pen is near | ⚠️ implemented, not tested yet |
| Mouse cursor drawn on tablet | ✅ implemented (sent as shape + position) |
| **Virtual monitor driver** (true extended screen, 2800×1752 @ 120 Hz) | ✅ installed and working; the host plugs it in per session |
| Local ink preview (volume down toggles) | ✅ verified with simulated strokes |
| Real S Pen by hand on the extended screen | ✅ works (tilt direction and side button not checked in detail yet) |

## Settings (on the tablet)

Tap **Settings** on the waiting screen, or **hold volume up** during a session. The PC host has no settings
UI: the tablet sends its settings when it connects. Options given on the host's command line override them.

| Setting | Choices | Applies |
|---|---|---|
| Codec | Auto (HEVC if the device can decode it) / H.264 / HEVC | reconnects |
| Refresh rate | Native / 60 Hz | reconnects |
| Quality | Low 20 / Standard 40 / High 60 Mbit/s | reconnects |
| Resolution | 100% / 75% / 50% of the tablet's (bigger UI on the PC, less work to stream) | reconnects |
| Pen only | Ignore finger touches; only the pen controls the PC | at once |
| Ink preview | See below | at once |

Palm rejection is always on (fingers are ignored while the pen is near the screen); Samsung's firmware does
most of this already. The mouse cursor is always drawn. The driver declares a hardware cursor, so Windows
leaves the cursor out of the video and only the tablet's overlay draws it (position updates take ~3 ms instead of
a video frame's ~20 ms).

A stream change ends the session, and the PC reconnects within a couple of seconds with the new settings.

## Ink preview (tablet side)

The tablet draws the last ~60 ms of each pen stroke itself, as a thin grey line straight under the nib, and
fades it out as the real ink arrives in the video. Ink then appears immediately instead of after the PC's
round trip (~30–50 ms with a real drawing app). It can't know your app's brush, so it's a generic line. It
isn't drawn while the side button is held or with the eraser end.

Off by default: over the USB link the stream is fast enough that the preview adds little. **Volume down** on
the tablet toggles it (the PC never sees that key). The setting is remembered.

## Install (any Windows 10 2004+ / 11 PC)

Run `Tabula-Setup-0.2.exe` (built with `installer\build.ps1`, see below). It asks for admin once, installs to
`C:\Program Files\Tabula` (Tabula, adb, the Android app and the virtual monitor driver), trusts the driver's
certificate and adds Start menu entries and optionally Start with Windows. Uninstall it under **Apps & features**:
that removes the driver, the certificate trust and the autostart entry. Your settings in `%APPDATA%\Tabula` are
kept.

On the phone or tablet, turn on **USB debugging** once (Developer options). When a device connects, Tabula installs
or updates the app on it, wakes its screen and opens the app. A PIN or pattern lock has to be unlocked by hand.
The faster USB network mode needs a rooted device.

The driver and app are signed with this project's own keys, not a commercial certificate. Windows SmartScreen
may warn about an unknown publisher, and installing means trusting this project's driver certificate on that PC.


**Android** (JDK from Android Studio, Gradle and AGP are already in the local cache):

```powershell
cd android
$env:JAVA_HOME = "C:\Program Files\Android\Android Studio1\jbr"
.\gradlew assembleRelease --offline
adb install -r app\build\outputs\apk\release\app-release.apk
```

The release build is signed with our own key: `android/release.jks` + `android/keystore.properties`. Both are
git-ignored. **Back them up together**: Android only accepts updates to an installed app that are signed with the
same key. Without them the release build falls back to the debug key.

**Windows host** (VS 2019 Build Tools, which include CMake and Ninja):

```powershell
host\build.bat
```

**Installer**: `pwsh -File installer\build.ps1` builds the host, the driver and the Android app and packages
`installer\Output\Tabula-Setup-<version>.exe` with Inno Setup 7 (installed per user, no admin).

**Icons** (app icon, tray/exe icon and `docs/icon.png`) are generated from one design:
`python tools/make_icons.py` (needs Pillow).

## Run

Start `host\build\tabula.exe`. It runs in the tray (no window) and waits for a device: plug in the tablet and
it launches the app on it, creates the virtual monitor and starts streaming. It reconnects by itself after
unplugging or when the tablet screen turns off. Quitting removes the virtual monitor.

**Tray menu** (click the Tabula icon):

* Status, e.g. "Connected: Galaxy Tab S8+ - USB network, HEVC 2800x1752 @ 120 Hz"
* **Encoder**: Auto (NVENC if available) / NVIDIA NVENC / Media Foundation (any GPU)
* **Connection**: Auto / USB network (rooted devices) / adb tunnel (any device)
* **Device**: first connected device, or a specific one from the list
* **Start with Windows**: runs Tabula at sign-in (per user, no admin)
* **Open log**: `%LOCALAPPDATA%\Tabula\tabula.log`
* **Quit Tabula**

PC settings are stored in `%APPDATA%\Tabula\settings.ini`. Changing one restarts the session. The stream settings
(codec, quality, resolution, ...) are chosen on the tablet, see above.

From a terminal: `tabula.exe --console` shows the log live. `--no-tray` runs without the tray icon. `--list`
lists the monitors.

### Transport (`--transport auto|usb|adb`)

* **USB network** (default when the tablet is rooted): the host uses adb + `su` to switch the tablet's USB mode
  to "RNDIS network + adb" and to bring up an IPv6 link-local address on that interface. It then connects
  straight to the app over TCP (port 47801). There is no DHCP and no gateway, so Windows routes no internet traffic
  through the tablet, and no admin rights are needed on the PC. Switching the USB mode drops adb for a few seconds
  the first time after plugging in.
* **adb tunnel** (fallback; works on any device with USB debugging): `adb reverse tcp:47800`, the app connects
  to it.

`auto` tries the USB network first and falls back to the adb tunnel if the tablet isn't rooted or the setup
fails. Tested: Tab S8+ (rooted) uses the USB network; Pixel 8 Pro (not rooted) falls back to the adb tunnel.

The NCM USB mode doesn't work on this Samsung: it declares the whole device as a communications device, and
Samsung's Windows driver then fails with Code 10, taking adb down too until a replug. Samsung's RNDIS mode
(`04E8:6864`, the one USB tethering uses) works with their driver, including adb.

Command-line options (they override the tray settings): `--display N`, `--size WxH` (encode resolution), `--hevc`, `--bitrate KBPS` (default 40000),
`--encoder auto|nvenc|mf`, `--vbv N`,
`--fps N`, `--transport auto|usb|adb`, `--serial S` (which adb device, when several are attached), `--no-adb`,
`--console`, `--no-tray`. `TD_STATS=1` logs the performance stats every 2 s (otherwise every 30 s).
Diagnostics: `--pen-test` and `--pen-monitor SECONDS` open a window covering all monitors and log the pen
events Windows delivers. Injected input can only land in that window. Set `TD_DEBUG=1` to log every
incoming pen sample.

## Virtual monitor driver (`driver/`)

Our own Indirect Display (IddCx 1.4) **user-mode** driver. While the host has a tablet session open, Windows sees
an extra monitor at the tablet's native mode (2800×1752 @ 120 Hz, plus 60 Hz and smaller same-aspect modes).
When the session ends, or the host exits or crashes, the monitor is unplugged again, so no ghost monitor is left
behind. The host captures it like any other monitor.

It's signed with **our own self-signed certificate**, so **Secure Boot stays on** and test-signing mode isn't
needed. That works because the driver runs in user mode.

### Install (once, needs admin)

```powershell
pwsh -File driver\install.ps1
```

It asks for UAC, trusts the certificate on this PC (Trusted Root + Trusted Publishers), creates the device
*Tabula Virtual Display* (under Display adapters) and installs the driver. To remove everything:

```powershell
pwsh -File driver\uninstall.ps1 -RemoveCertificate
```

### Rebuild

```powershell
driver\build.bat
```

This compiles the driver and `tdsetup.exe`, generates the catalog and signs everything. It needs the WDK
headers and libraries: Microsoft's NuGet packages `Microsoft.Windows.WDK.x64`, `Microsoft.Windows.SDK.CPP` and
`Microsoft.Windows.SDK.CPP.x64` (10.0.26100.6584), extracted to `%LOCALAPPDATA%\tabletdisplay-wdk`. No WDK
installer or Visual Studio 2022 is needed.

### The signing key: back it up

The private key is in your user certificate store (`certmgr.msc` → Personal → *Tablet Display Driver Signing*,
thumbprint `7D7B1F65…`). Anyone holding it can sign software this PC will trust, so back it up and keep it
private:

```powershell
pwsh -File driver\backup-key.ps1
```

It asks for a password and saves `TabletDisplaySigning.pfx` on your Desktop (or pass `-Path E:\somewhere.pfx`).

For extra safety, delete it from the store afterwards (`Remove-Item $c.PSPath`) and re-import the .pfx only when
you rebuild the driver.

## Things found along the way

* Synthetic pointer coordinates are relative to the **virtual-screen origin**, not desktop coordinates.
  With a monitor to the left of the primary one, the plain mapping is shifted (handled in `inject.cpp`).
* IddCx: `IDDCX_ADAPTER_CAPS::MaxDisplayPipelineRate` must be at least the `RequiredBandwidth` of the
  modes. Left at 0, Windows rejects every mode (`SetDisplayConfig` error 31). On top of that, it switches
  off another monitor while the unusable one is attached.
* The first time a new set of monitors appears, Windows may not choose "Extend". The host requests it
  (`SDC_TOPOLOGY_EXTEND`) and Windows remembers it from then on. Arrange the monitors once in Display settings.
* `host\tools\vmtest.exe W H HZ` plugs the virtual monitor, checks with Windows whether it can be enabled
  (without changing anything), and prints the driver's internal log (`IOCTL_TD_GETLOG`).
* Pen hover does not move `GetCursorPos` over apps that handle `WM_POINTER` themselves, such as Chromium or
  Discord, so the cursor position can't be used to check pen injection. Use `--pen-monitor`.

## Performance

The host prints its stats every 2 s, together with the tablet's (sent back as `C_STATS`). The tablet syncs its
clock to the host's over ping/pong, so every latency below is measured from **the moment Windows presented the
frame** on the virtual monitor.

Run a repeatable worst case (dense text scrolling at the refresh rate, in a window covering only the tablet
screen):

```powershell
$env:TD_MOTION_TEST = "20"; host\build\tabula.exe --no-tray
```

Measured on 2026-11-30 (2800×1752 @ 120 Hz, RTX 5070 Ti → Tab S8+, adb transport):

Average of 20 s of motion per run, in ms since Windows presented the frame:

| Transport, codec | sent | arrived | decoded (avg) | decoded (p95) |
|---|---|---|---|---|
| adb tunnel, H.264 | 9.4 | 21.2 | 31.0 | 46.9 |
| **USB network, H.264** | 8.5 | **13.1** | **22.5** | **36.4** |
| adb tunnel, HEVC | 8.1 | 19.1 | 28.2 | 41.8 |
| **USB network, HEVC** | 7.9 | **12.2** | **21.6** | **35.9** |

After that, the tablet decodes asynchronously and the host uses NVENC directly (USB network):

| Encoder | encode | sent | arrived | decoded (avg) | decoded (p95) | worst per 2 s |
|---|---|---|---|---|---|---|
| Media Foundation, H.264 | 5.4 | 8.3 | 12.5 | 22.6 | 40.5 | 77 |
| **NVENC direct, H.264** | 3.5 | 6.6 | 9.5 | **18.1** | **22.1** | **26** |
| **NVENC direct, HEVC** | 3.0 | 5.9 | 8.7 | **16.5** | **20.9** | **24** |

"sent" is waiting for the next 120 Hz slot plus encoding (about 5 ms). Decoding takes about 9 ms. The USB network
cuts the transfer from about 12 ms to about 4 ms. The adb tunnel also couldn't sustain 120 fps with H.264.

On top of that comes up to one tablet refresh (8 ms) until it's on screen. The decoder's frame-rendered
callback on this device only echoes timestamps, so that last step isn't measured.

Driver pacing and 60 Hz (NVENC H.264, USB network):

| | present→sent | arrived | decoded avg | decoded p95 |
|---|---|---|---|---|
| 120 Hz, driver unpaced | 6.8 | 9.8 | 18.0 | 23.0 |
| **120 Hz, driver paced** | 6.2 | 9.1 | **17.7** | **22.0** |
| 60 Hz (`--fps 60`), paced | 6.4 | 12.0 | 20.6 | 25.2 |

The driver holds each frame until the next refresh tick of the active mode. Otherwise Windows composes the
virtual monitor at 200+ fps that nobody sees. The latency gain is small, the GPU work saved isn't.
`--fps 60` sets the virtual monitor and the encoder to 60 Hz. It halves the work and data, for weaker PCs, the
adb tunnel or battery, but costs ~3 ms decoding plus a longer wait for the display refresh.

Pen to ink (`TD_INK_TEST=<s>` opens a minimal drawing window on the tablet screen; strokes simulated with
`adb shell input stylus swipe`):

| Stage | avg | p95 |
|---|---|---|
| Tablet pen event → PC | 3.0 ms | ~5 ms |
| Injected → frame with the ink presented | 2.1 ms | ~4 ms |
| Presented → decoded on the tablet | 15.2 ms | ~19 ms |
| **Pen → ink decoded** | **~20 ms** | |

Then add up to one tablet refresh (8 ms), the drawing app's own rendering (usually 1–3 of its frames) and the
S Pen digitiser.

Things found:
* Windows composes an indirect display as fast as the driver takes frames (200+ fps). The host caps encoding
  at the tablet's refresh rate and always takes the newest frame. Without the cap it sent ~176 fps / 56 Mbit/s.
* NVENC's speed preset (`TD_SPEED=0`) changed nothing measurable.
* adb was the largest and most erratic stage (ping RTT 3 ms idle, 20–35 ms while video flows). This led to
  the USB network transport.
* The stutter spikes (70–90 ms) came from single huge frames (400–700 KB instead of ~40 KB) on full-screen
  changes, which take ~40 ms over USB. NVIDIA's Media Foundation encoder ignores the rate-control buffer
  size, so the host now uses NVENC directly (`--encoder auto|nvenc|mf`), with a VBV cap of 3 frames
  (`--vbv N`). Media Foundation stays as the fallback for AMD/Intel GPUs and is told the same cap.
* The tablet decodes asynchronously (MediaCodec callbacks), so network reads never wait for the decoder.
  Frames that arrive more than 30 ms late are logged with their size (`adb logcat -s TabletDisplay`).

## Optimization ideas (later)

* Replace Media Foundation with the NVENC SDK directly (finer control: intra refresh, no IDR spikes,
  slice output, lower queueing).
* Encode only dirty rectangles / lower the bitrate when idle. Raise the bitrate for 2800×1752 @ 120.
* Read the pen directly from `/dev/input/event8` (rooted) to skip Android's input pipeline. This is
  probably a small gain; measure first.
* AOA (Android Open Accessory) or raw USB bulk transfer instead of adb to remove adb's overhead.
* Predict pen position on the tablet and draw a local "ink preview" to hide round-trip latency.
