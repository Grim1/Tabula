# Optimizations

Latency was measured at every step (see [ARCHITECTURE.md](ARCHITECTURE.md#measurements)): from the moment Windows
presents a frame until the device has decoded it. It went from ~31 ms average with 70–90 ms spikes to ~17 ms with
the worst frame around 25 ms.

## Done

| Change | Effect |
|---|---|
| **Cap encoding at the device's refresh rate**, always taking the newest frame | Windows composed the virtual monitor at ~220 fps; we were sending ~176 fps / 56 Mbit/s to a 120 Hz screen. Now a steady 120 fps / ~40 Mbit/s. |
| **USB network instead of the adb tunnel** (rooted devices) | Transfer ~12 ms → ~4 ms; adb's round trip jumped to 20–35 ms under load. Also replaced the idea of AOA/raw USB (below). |
| **Asynchronous decoding** on the device | Network reads no longer stall behind a busy decoder. Arrival p95 ~23 → ~15 ms. |
| **NVENC directly** instead of NVIDIA's Media Foundation encoder, with a **frame-size cap (VBV, 3 frames)** | Full-screen changes produced single 400–700 KB frames (~40 ms over USB); the Media Foundation wrapper ignores the cap. Worst frame 77 → 26 ms, encoding ~5.4 → ~3.5 ms. Media Foundation stays as the fallback for other GPUs. |
| **HEVC** when the device can decode it (codec *Auto*) | ~1.5 ms faster than H.264 and less bandwidth for the same quality. |
| **Driver paces the virtual monitor** to its refresh rate | ~0.5 ms; mainly stops Windows composing frames nobody sees. |
| **Hardware cursor** in the driver; the device draws the cursor | The cursor moves with ~3 ms latency instead of ~20 ms, and no longer forces video frames. |
| **Ink preview** (optional) | Draws fresh strokes locally. Off by default: over USB the stream is fast enough that it adds little, and it can't match the app's brush. |
| **Keep the video going while the pen is in use** | Measured pen to on screen (below): when nothing on the PC changes, no video reaches the tablet, its compositor goes idle, and the first frame with new ink then took ~17 ms from decoded to on screen instead of ~6. While any pen event (hover included) arrived in the last second, the host now repeats the last frame every refresh (a few hundred bytes, ~0.3 Mbit/s), and a new image goes out right after a repeat instead of waiting a period. Pen to on screen ~37 → ~25 ms. |
| **Pen and touch written straight to the socket** on the device's input thread | Handing each event to the writer thread cost ~1.2 ms. Pen event → PC ~4.3 → ~3 ms. |
| **Split-frame encoding** (NVENC, HEVC) | GPUs with several NVENC engines encode strips of a frame in parallel; the driver only does it by itself at about 4K. Forced on: encoding 2.9 → 2.0 ms at 2800×1752 (RTX 5070 Ti). `TD_SPLIT=0` turns it off. Pen to on screen with both changes: ~25 → ~23.5 ms. |
| **60 Hz option** | Halves the work and data for weaker PCs, the adb tunnel or battery; costs ~3 ms plus a longer display wait. |

## Considered, not done

| Idea | Why not |
|---|---|
| **Read the pen directly from `/dev/input`** (root), skipping Android's input pipeline | Pen to PC measures ~3 ms in total, including Android's dispatch. At most ~1 ms to gain, root-only and device-specific. |
| **AOA (Android Open Accessory) / raw USB bulk transfer** instead of TCP | The USB network link already brought the transfer down to ~3–4 ms. Raw USB might save ~1 ms, but needs a custom Windows USB driver path and works differently per device. |
| **Intra refresh** instead of full keyframes | Keyframes are already capped like every frame, so they no longer cause spikes, and mid-session keyframes are rare. Intra refresh costs ~5–10% quality all the time (a refresh band in every frame, sometimes visible on still screens), recovers over ~0.5 s instead of one frame, and some Android decoders handle it badly. |
| **Slice pipelining** (send each frame in strips as they're encoded) | ~2 ms at best: Android's decoder still waits for the whole frame (the Tab S8+ decoder reports no `FEATURE_PartialFrame`), so only encode and transfer overlap, and frames with fresh ink are small. Split-frame encoding (above) took most of the encode time instead. |
| **Encode only dirty rectangles** | Hardware encoders encode whole frames; unchanged areas already cost almost nothing, and a still screen isn't sent at all. |
| **Shave the display step on the device** (frame timing APIs) | Android adds up to one refresh between decoded and on screen. Gains vary by device and can't be verified without a high-speed camera. |
| **NVENC quality/speed preset** (`TD_SPEED`) | Measured: no difference. NVENC's fastest preset (P1) is used. |
| **Faster decoding on the device** | Measured on the Tab S8+ (Qualcomm): `KEY_OPERATING_RATE` saves ~2 ms and the `vendor.qti-ext-dec-*` keys ~0.7 ms (both used); realtime priority and `KEY_LOW_LATENCY` change nothing on top; the separate `c2.qti.hevc.decoder.low_latency` decodes exactly as fast. Block-model input (`LinearBlock`) made the decoder fail every frame. `queueInputBuffer` itself takes ~1.4 ms whatever the frame size. Half resolution only saves ~1.3 ms. |
| **Time sends to the device's refresh** | The device reported when frames finished decoding relative to its refresh and the host shifted its encode schedule. ~0.5 ms, within run-to-run noise; aiming closer than ~2 ms before the refresh made frames miss it. The display driver can't help either: Windows composes the virtual monitor on its own (up to ~220 fps) whatever the driver's pacing. |
