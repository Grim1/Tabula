# How Tabula works

Three parts, all in this repository: the Windows **host** (`host/`, `tabula.exe`), a Windows **virtual display
driver** (`driver/`), and the Android **app** (`android/`). The only outside pieces are Windows' and Android's
built-in APIs, NVIDIA's driver-provided encoder, and `adb`.

```
 Windows PC                                                         Android device
 ┌──────────────────────────────────────────────────┐    USB      ┌─────────────────────────────────┐
 │ Tabula virtual display driver (IddCx)            │             │                                 │
 │   └► Desktop Duplication (GPU texture)           │             │ MediaCodec, hardware decode     │
 │        └► D3D11 video processor: BGRA → NV12     │             │  (async) ─► SurfaceView, 120 Hz │
 │             └► NVENC (or Media Foundation)       │  TCP over   │ + cursor overlay                │
 │                  H.264/HEVC, low-latency CBR  ───┼─────────────►│ + optional ink preview          │
 │                                                  │  USB network│                                 │
 │ InjectSyntheticPointerInput (pen, touch)  ◄──────┼─────────────┤ S Pen + touch, unbuffered       │
 │ pressure, tilt, side button, eraser, multitouch  │  or adb     │                                 │
 └──────────────────────────────────────────────────┘             └─────────────────────────────────┘
```

Frames stay on the GPU from capture to encoder: no CPU copies.
The messages are documented in [PROTOCOL.md](PROTOCOL.md).

## Host (`tabula.exe`)

A tray app (Windows GUI subsystem). The streaming service runs on its own thread:

1. Finds a device over adb, installs or updates the bundled app if needed, wakes the screen and opens the app.
2. Connects (see *Connection modes*), reads the device's HELLO (screen size, refresh rate, its settings,
   whether it can decode HEVC, its name).
3. Asks the driver to plug in a virtual monitor with the device's mode, waits for Windows to bring it up (and
   requests *Extend* if Windows picked another layout for a new set of monitors). The monitor is found by
   identity (named "Tabula" on an indirect display), not by size: Windows applies the resolution the user last
   chose for it in Display settings, and Tabula streams whatever that is. If it doesn't come up, Tabula says so
   in the tray and retries; it only falls back to streaming an existing monitor when the driver isn't installed.
4. Captures that monitor with Desktop Duplication, converts to NV12 on the GPU and encodes with NVENC directly
   (Media Foundation as the fallback for AMD/Intel). Encoding is capped at the device's refresh rate and always
   uses the newest frame. A still screen is re-encoded a few times to sharpen, then nothing is sent.
5. A reader thread injects pen and touch input, answers pings, and handles keyframe requests.

Pen coordinates are mapped to the monitor's *current* position (re-read every 250 ms), so rearranging monitors
doesn't break the pen. Synthetic pointer coordinates are relative to the virtual-screen origin, not the desktop.

The mouse cursor isn't in the video: the driver declares a hardware cursor, and the host sends the cursor's shape
and position separately. The device draws it as an overlay, so it moves with about 3 ms latency instead of a video
frame's ~20 ms.

All commands (adb) run without console windows, and sockets aren't inherited by child processes (adb's server
outlives Tabula and would otherwise keep its port).

## Virtual display driver

An Indirect Display Driver (IddCx 1.4, user mode, UMDF 2). Windows lists it as *Tabula Virtual Display*.

* Creates one monitor on request (IOCTL from the host) with an EDID named "Tabula" and modes derived from the
  device: native, 60 Hz, and 75%/66%/50% scaled. It's removed when the handle that plugged it closes, including
  when the host crashes, so no ghost monitor is left behind.
* Paces the swap chain to the active refresh rate. Otherwise Windows composes an indirect display as fast as the
  driver takes frames (200+ fps).
* Declares a hardware cursor (see above) and keeps a small log the host can read (`vmtest log`).
* Signed with the project's own certificate. Because it's a user-mode driver, a trusted self-signed signature is
  enough: Secure Boot stays on, no test-signing mode.

Lessons learned:
* `IDDCX_ADAPTER_CAPS::MaxDisplayPipelineRate` must be at least each mode's `RequiredBandwidth`. Left at 0,
  Windows rejects every mode (`SetDisplayConfig` error 31) and even switches off another monitor while the unusable
  one is attached.
* A monitor without an EDID got no usable modes. With an EDID (parsed by our own callback), it works.

## Connection modes

* **USB network** (rooted devices; the default when available). The host uses adb + `su` to switch the device's USB
  mode to *RNDIS network + adb* and brings up an IPv6 link-local address with its own routing table on that
  interface. It then connects to the app over TCP (port 47801), matching the Windows network adapter by MAC address.
  There's no DHCP and no gateway, so Windows routes no internet traffic through the device, and no admin rights are
  needed. On a Samsung, the NCM USB mode fails: Samsung's Windows driver rejects it with Code 10. The RNDIS mode
  (`04E8:6864`, the one USB tethering uses) works.
* **adb tunnel** (any device with USB debugging). `adb reverse tcp:47800`: the app connects to it and adb forwards.
  Simpler, but slower and more erratic (see below).

`Auto` tries the USB network first and falls back to the adb tunnel. Tested: Galaxy Tab S8+ (rooted) on the USB
network; Pixel 8 Pro (not rooted) on the adb tunnel.

## Android app

* Decodes with MediaCodec in asynchronous mode, so network reads never wait for the decoder. If the decoder falls
  behind, queued frames are dropped and a keyframe is requested instead of letting latency build up.
* Takes pen and touch input at the Activity level with unbuffered dispatch (every sample, not once per frame).
  Tilt is converted from Android's tilt + orientation to Windows' X/Y tilt. Hover-exit is delayed briefly so a pen
  touching down doesn't flicker out of range. Fingers are ignored while the pen is near (palm rejection).
* Settings live on the device and are sent in HELLO; the host applies them per session.
* The ink preview draws the last ~60 ms of each stroke locally and fades it as the real ink arrives.

## Measurements

The device syncs its clock to the host's over ping/pong, so latencies are measured from **the moment Windows
presented the frame** on the virtual monitor. Set `TD_STATS=1` to log them every 2 s. 2800×1752 @ 120 Hz,
RTX 5070 Ti → Galaxy Tab S8+, 20 s of dense scrolling text (`TD_MOTION_TEST`):

| Setup | sent | arrived | decoded avg | decoded p95 | worst per 2 s |
|---|---|---|---|---|---|
| adb tunnel, Media Foundation H.264 | 9.4 | 21.2 | 31.0 | 46.9 | 70–90 |
| USB network, Media Foundation H.264 | 8.5 | 13.1 | 22.5 | 36.4 | 70–90 |
| **USB network, NVENC H.264** | 6.6 | 9.5 | **18.1** | **22.1** | **26** |
| **USB network, NVENC HEVC** | 5.9 | 8.7 | **16.5** | **20.9** | **24** |
| NVENC H.264, driver paced, 60 Hz | 6.4 | 12.0 | 20.6 | 25.2 | |

All in ms. "sent" = waiting for the next refresh slot + encoding (NVENC ~3 ms). Decoding takes ~9 ms. Then comes up
to one display refresh (8 ms at 120 Hz) until it's on screen. Android's frame-rendered callback on this device only
echoes timestamps, so that last step isn't measured.

Pen to ink (`TD_INK_TEST`, strokes simulated with `adb shell input stylus swipe`): tablet pen event → PC 3.0 ms,
injected → frame with the ink presented 2.1 ms, presented → decoded 15.2 ms; **~20 ms** pen to decoded ink, plus
the display refresh, the drawing app's own rendering and the S Pen digitiser.

**Pen to on screen** (with `TD_INK_TEST`): on each pen touchdown the test window also paints a block, and the
first frame Windows presents after it is marked (video flag `0x10`, carrying the touchdown's tablet event time).
The app logs `TabulaInk: tap <event ns> released <ns>` when that frame goes to the display, and
`dumpsys SurfaceFlinger --latency '<SurfaceView BLAST layer>'` gives when it was actually on screen. Taps come
from `adb shell input stylus tap` at random intervals. Tab S8+, 120 Hz, 30 taps per run:

| | pen → decoded | decoded → on screen | pen → on screen |
|---|---|---|---|
| video idle between taps (`TD_NO_KEEPALIVE=1`) | ~19.5 | ~17.5 | **~37** |
| video kept alive while the pen is in use | ~19.5 | ~6 | **~25** |
| + pen written straight to the socket, split-frame encoding | ~17 | ~6 | **~23.5** |

Runs differ by about 1 ms on their own. The first tap after a long pause is slower (~40 ms), because the video is
only kept alive once pen events arrive; with a real S Pen, hovering starts it before the pen touches.

### Filmed with a camera (what you'd actually see)

The numbers above start when Android hands Tabula the pen event and end in a minimal test window on the PC. To
include everything (the S Pen digitiser, Android's touch handling and a real drawing app), the tablet was filmed in
slow motion: Pixel 8 Pro at 1/8× (240 fps, ~4.17 ms per frame), Tabula 0.2.5, Krita with a hard round brush
(*b) Basic-1*, no pressure), Galaxy Tab S8+ at 120 Hz over the USB network, RTX 5070 Ti.

| What | How it was counted | Result |
|---|---|---|
| Pen touches → first colour of the dot | Camera at glass level from the side: contact is the frame where the tip meets its reflection in the glass; then the first frame the dot has any colour. Counted by hand, ~10 taps. | **6 frames ≈ 25 ms** |
| Pen touches → a line starts | Same, for short strokes. Krita needs a couple of pen samples before it draws a segment. | **8 frames ≈ 33 ms** |
| Ink following a moving pen | Slow continuous loops. Per frame, the pen tip's position and where new ink appeared; the time shift that best maps the tip's path onto the ink's path (with a fixed offset for the camera angle) is the delay. Two clips, 193 and 362 ink samples, both with a sharp best fit at 10 frames (~2–3 px error). | **≈ 40 ms** |

Each hand count is good to about ±1 frame (±4 ms). The loop result is the most precise but includes Krita's own
stroke processing: it draws a line *between* pen samples, so the line's end always trails the newest one a little.

**Your numbers will differ.** They depend on the tablet (its digitiser, decoder and display), the PC's GPU (NVENC
with one or more encoder engines, or Media Foundation on other GPUs), the connection (USB network on rooted devices,
the adb tunnel otherwise, which adds several ms), the refresh rate, and above all the drawing app and brush.

**Repeating it:** any phone that films 240 fps works. Film from the side at glass level for taps (so contact is
visible as the tip meeting its reflection), or from above at ~45° for loops. Step through the video one frame at a
time (Avidemux shows frame numbers; VLC only steps forward with *E*) and count frames, then multiply by 1000 / fps.

What the measurements showed along the way is in [OPTIMIZATIONS.md](OPTIMIZATIONS.md).
