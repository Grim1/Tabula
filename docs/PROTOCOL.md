# Wire protocol (v2)

One TCP connection over the USB cable, set up one of two ways (same messages either way):

* **USB network** (rooted tablet): the tablet app listens on port 47801. The host connects to the tablet's
  IPv6 link-local address on the RNDIS USB interface (`[fe80::…%ifindex]:47801`). The app only accepts
  connections from an IPv6 link-local address on its USB network interface (`rndis*`, `usb*`, `ncm*`); anything
  else, e.g. over Wi-Fi, is closed at once, so another device on the network can't take over the session.
* **adb tunnel**: the Windows host listens on `127.0.0.1:47800`. `adb reverse tcp:47800 tcp:47800` makes that
  port reachable from the tablet as its own `127.0.0.1:47800`, and the app connects to it.

If a direct connection arrives during an adb session, it replaces that session. `TCP_NODELAY` is on at both ends.

Every message: `u8 type`, `u32 length` (little-endian), then `length` bytes of payload.
All integers and floats are little-endian.

## Host → tablet

| type | name         | payload |
|------|--------------|---------|
| 0x01 | CONFIG       | `u32 width, u32 height, u32 codec` (0 = H.264, 1 = HEVC). Sent before the first video frame; tablet (re)creates its decoder. |
| 0x02 | VIDEO        | `u8 flags` (1 = keyframe, 2 = codec config, 0x10 = ink-test mark), `i64 ptsUs` (host clock in µs when Windows presented the frame), with flag 0x10 a `u64` tablet event time of the pen touchdown this frame first shows (only sent with `TD_INK_TEST`), then one Annex-B access unit. |
| 0x03 | CURSOR_POS   | `i32 x, i32 y, u8 visible` — position of the cursor hotspot in video pixels. |
| 0x04 | CURSOR_SHAPE | `i32 w, i32 h, i32 hotX, i32 hotY`, then `w*h` pixels as 32-bit ARGB (`0xAARRGGBB`, unpremultiplied). |
| 0x05 | PONG         | `u64` echoed from PING, then `i64` host time in µs (same clock as video `ptsUs`). |

## Tablet → host

| type | name     | payload |
|------|----------|---------|
| 0x10 | HELLO    | `u32 version, u32 screenW, u32 screenH, u32 refreshHz`; from v2 also `u32 codec` (0 auto, 1 H.264, 2 HEVC), `u32 fps`, `u32 bitrateKbps`, `u32 scalePct`, `u32 caps` (bit 0: can decode HEVC), then `u16 len` + UTF-8 device name (shown in the PC tray). 0 = host default. |
| 0x11 | PEN      | `u8 action, u8 buttons, f32 x, f32 y, f32 pressure, f32 tiltX, f32 tiltY, f32 rotation, u64 eventTimeNs` |
| 0x12 | TOUCH    | `u8 count`, then `count` × (`u32 id, u8 state, f32 x, f32 y`) — the full list of active finger contacts. |
| 0x13 | KEYFRAME | empty — asks the encoder for an IDR frame (sent after a decoder hiccup). |
| 0x14 | PING     | `u64 t` (tablet `System.nanoTime()`). |
| 0x15 | STATS    | UTF-8 text line with the tablet's fps/latency stats; the host logs it. |
| 0x16 | CLOCK    | `i64 offsetUs`: host µs = tablet `System.nanoTime()` / 1000 + offsetUs (from the ping/pong sync; used to time pen samples). |

* `x`, `y` are normalised 0..1 over the video area.
* pen `action`: 0 hover, 1 down, 2 move (in contact), 3 up, 4 left proximity.
* pen `buttons`: bit 0 = barrel (side) button, bit 1 = eraser.
* `pressure` 0..1; `tiltX`/`tiltY` in degrees (-90..90, Windows convention: +X = right, +Y = toward the user).
* touch `state`: 1 down, 2 move, 3 up, 4 cancel (lifted without acting on it: a palm, no tap or right-click).
