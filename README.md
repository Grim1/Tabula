# Tabula

<img src="docs/icon.png" width="96" align="right" alt="Tabula icon">

*Tabula* (Latin: writing tablet) turns an Android tablet into an **extra screen** for your Windows PC **and** a
**pressure-sensitive pen tablet**, over a USB cable. Draw, write and point with the pen directly on your PC's
desktop. It was built for a Samsung Galaxy Tab S8+ with its S Pen and works with other Android devices too.

> [!WARNING]
> **Tabula is not signed with a paid code-signing certificate.** The installer, the Windows driver and the Android
> app are signed with this project's own keys. As a result:
>
> * **Windows SmartScreen** may say *"Windows protected your PC"* or *"Unknown publisher"* when you run the
>   installer. Choose **More info → Run anyway** if you trust where you got it.
> * **Installing makes your PC trust this project's driver certificate** (that's what lets the virtual monitor
>   driver load without turning off Secure Boot or enabling test mode). Only install Tabula from a source you trust.
>   Uninstalling removes that trust again.

## What it does

* **A real extended screen.** Windows sees the tablet as another monitor at its native resolution and refresh rate
  (e.g. 2800×1752 at 120 Hz). Drag windows onto it, arrange it in Display settings like any monitor.
* **Pen input as a real Windows pen.** Pressure, tilt, the side button (right-click) and the eraser work in drawing
  and note apps (Krita, Photoshop, OneNote, Paint, ...). Fingers work as Windows touch input, and palms are ignored
  while the pen is near the screen.
* **Low latency.** Filmed at 240 fps on a Galaxy Tab S8+ (120 Hz) with an RTX 5070 Ti, drawing in Krita: about
  25 ms from the pen touching the glass to the first ink, and about 40 ms for the ink to follow a moving pen. Your
  numbers will vary with the tablet, the GPU, the connection and the drawing app. See
  [the measurements](docs/ARCHITECTURE.md#filmed-with-a-camera-what-youd-actually-see) and how to repeat them.
* **Starts by itself.** Plug the tablet in: Tabula opens the app on it, wakes the screen and connects. Unplug it and
  the extra monitor disappears.

## Requirements

* **PC:** Windows 10 (version 2004 or newer) or Windows 11, 64-bit, with a GPU that has a hardware video encoder.
  NVIDIA GPUs get the lowest latency; AMD and Intel should work through Windows' standard encoder interface.
* **Tablet or phone:** Android 14 or newer, with **USB debugging** turned on (see below). A rooted device can use a
  faster connection (optional).
* A USB cable. A good USB 3 cable is best.

Tested so far: Windows 11 with an NVIDIA RTX 5070 Ti, a Samsung Galaxy Tab S8+ (Android 16, rooted) and a
Google Pixel 8 Pro (not rooted). Other combinations should work but haven't been tried yet.

## Install

1. Run **`Tabula-Setup-0.2.exe`** and click through it (it asks for administrator rights once, for the driver).
   Tick *Start Tabula when I sign in* if you want it to run automatically.
2. On the tablet, turn on **USB debugging**, once:
   * *Settings → About tablet → Software information* → tap **Build number** 7 times (this unlocks Developer options).
   * *Settings → Developer options* → turn on **USB debugging**.
3. Plug the tablet into the PC. The tablet asks **"Allow USB debugging?"**: tick *Always allow from this computer*
   and tap **Allow**.
4. Tabula installs its app on the tablet, opens it, and a new monitor appears in Windows. The first time, open
   **Settings → System → Display** on the PC and drag the new screen to where the tablet sits on your desk.

Tabula lives in the **tray** (the icons at the bottom right of the taskbar; you may need to click `^`).

## Using Tabula

**On the PC: the tray icon menu**

* The **status line** shows what's connected, e.g. *Connected: Galaxy Tab S8+ - USB network, HEVC 2800x1752 @ 120 Hz*.
* **Encoder**: Auto (recommended), NVIDIA NVENC, or Media Foundation (any GPU).
* **Connection**: Auto (recommended), USB network (rooted devices only), or adb tunnel (any device).
* **Device**: which phone or tablet to use when more than one is plugged in.
* **Reinstall app on device**, **Start with Windows**, **Open log**, **Quit Tabula**.

**On the tablet: settings**

Tap **Settings** on the waiting screen, or **hold volume up** while connected.

| Setting | Choices |
|---|---|
| Codec | Auto (recommended), H.264, HEVC |
| Refresh rate | Native (e.g. 120 Hz) or 60 Hz (less work and battery, a bit more latency) |
| Quality | Low 20 / Standard 40 / High 60 Mbit/s |
| Resolution | 100%, 75% or 50% (lower = larger text and icons on the PC, less work to stream) |
| Pen only | Ignore finger touches completely; only the pen controls the PC. (With it off, fingers work and palm rejection is always on.) |
| Ink preview | Draw fresh pen strokes on the tablet itself until the PC's ink arrives |

Changing codec, refresh rate, quality or resolution reconnects for a second or two.

**Shortcuts on the tablet:** hold **volume up** for settings; **volume down** turns the ink preview on or off.

## Troubleshooting

* **Nothing happens when I plug the tablet in.** Check that USB debugging is on and that you allowed this PC (step 3
  above). If the tablet has a PIN or pattern lock, unlock it: Tabula wakes the screen but can't unlock it.
* **The new screen is in the wrong place, or text is tiny/huge.** Arrange it and set its *Scale* in
  **Settings → System → Display**. Windows remembers it. You can also pick a lower *Display resolution* for the
  Tabula screen there (or *Resolution* in the tablet's settings): text gets larger and streaming gets lighter,
  but the picture is a bit softer. Windows remembers that choice too, and it reconnects in a second or two.
* **A dialog or menu in some app looks cut off on the tablet.** Some apps (e.g. some Chromium-based browsers) draw
  dialogs wrongly when monitors use different scaling. It's the app, not Tabula. Using the same *Scale* on both
  screens avoids it.
* **"App install failed" in the tray status.** An older Tabula app signed differently is on the device. Uninstall
  the Tabula app on the device and plug it in again.
* **Holding the pen still opens a right-click menu** (e.g. Krita's pop-up palette). That's Windows' *press and hold*
  for pens. To turn it off: Start → search **Pen and Touch** → **Pen Options** → select **Press and hold** →
  **Settings** → untick **Enable press and hold for right-clicking**.
* **A second, small cursor appears near the pen tip.** That's Windows' pen cursor; the tablet already shows where the
  pen is. Turn it off in **Settings → Bluetooth & devices → Pen & Windows Ink → Show cursor**.
* **My hand on the screen still clicks or scrolls.** Palm rejection is built in, but if your drawing hand still gets
  through (it's tuned on a Galaxy Tab S8+), turn on **Pen only** in the tablet's settings.
* **Pen strokes lag more than usual.** Check the tray's status line: a rooted device should say *USB network*. The
  *adb tunnel* works with any device but is noticeably slower.
* **The tablet is plugged in for hours.** Keeping a battery at 100% while it's charging wears it out faster. On
  Samsung devices turn on **Settings → Battery → Protect battery** (stops at 85%; the name differs a little between
  One UI versions); other brands have similar options.
* **Something else.** Tray menu → **Open log**, and include the log if you
  [report a problem](https://github.com/Grim1/Tabula/issues/new/choose).

## Uninstall

**Settings → Apps → Installed apps → Tabula → Uninstall.** This removes Tabula, the virtual monitor driver, the trust
in its certificate and the autostart entry. Your settings stay in `%APPDATA%\Tabula` (delete that folder to remove them
too). Remove the app on the tablet like any other app.

## Privacy

Tabula has no accounts, no telemetry and no internet connection. Everything goes over the USB cable between your PC
and your device. The only files it writes are its settings (`%APPDATA%\Tabula`) and a log (`%LOCALAPPDATA%\Tabula`).

## How it works (short)

The PC part captures the virtual monitor's picture on the GPU, compresses it with the graphics card's hardware video
encoder, and sends it over USB. The app on the tablet decodes it with the tablet's hardware decoder and shows it
full screen, and sends pen and touch input back, which the PC injects as a real Windows pen and touch screen. The
extra monitor comes from Tabula's own small Windows display driver. Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Documentation

* [How it works](docs/ARCHITECTURE.md): components, data path, connection modes, measurements, lessons learned
* [Building from source](docs/BUILDING.md): tools, build steps, signing keys, the installer, developer options
* [Optimizations](docs/OPTIMIZATIONS.md): what was done for latency, and what was considered and why it wasn't done
* [Wire protocol](docs/PROTOCOL.md): the messages between the PC and the device

## License

Tabula is free software: you can redistribute it and/or modify it under the terms of the
**GNU General Public License, version 3** (GPL-3.0), as published by the Free Software Foundation. It comes
with **no warranty**. See [LICENSE](LICENSE) for the full text.

In short: you may use, study, change and share it. If you distribute it, changed or not, you must make the
source available under the same license.

Copyright © 2026 the Tabula contributors.

## Third-party components

* **adb** (Android Debug Bridge) from Google's Android SDK Platform-Tools, Apache License 2.0. It's included in the
  installer; its notice file is installed as `adb-NOTICE.txt`.
* **nvEncodeAPI.h** (NVIDIA Video Codec SDK header, via FFmpeg's nv-codec-headers), MIT License. NVIDIA's encoder
  itself is part of the graphics driver and isn't included.
