// Wire protocol shared with the Android client. See docs/PROTOCOL.md.
#pragma once
#include <cstdint>

namespace proto {

constexpr uint16_t kPort = 47800;
constexpr uint32_t kVersion = 1;

enum MsgType : uint8_t {
    H_CONFIG = 0x01,
    H_VIDEO = 0x02,
    H_CURSOR_POS = 0x03,
    H_CURSOR_SHAPE = 0x04,
    H_PONG = 0x05,

    C_HELLO = 0x10,
    C_PEN = 0x11,
    C_TOUCH = 0x12,
    C_KEYFRAME = 0x13,
    C_PING = 0x14,
    C_CLOCK = 0x16,  // i64 offsetUs: host_us = tablet_ns / 1000 + offsetUs
    C_STATS = 0x15,  // UTF-8 text line with the tablet's latency/fps stats (logged by the host)
};

enum Codec : uint32_t { CODEC_H264 = 0, CODEC_HEVC = 1 };
// VF_INK_MARK (ink test only): a u64 tablet pen-touchdown event time follows ptsUs; the frame first shows that ink.
enum VideoFlags : uint8_t { VF_KEY = 1, VF_CONFIG = 2, VF_INK_MARK = 0x10 };
enum PenAction : uint8_t { PEN_HOVER = 0, PEN_DOWN = 1, PEN_MOVE = 2, PEN_UP = 3, PEN_LEAVE = 4 };
enum PenButtons : uint8_t { PB_BARREL = 1, PB_ERASER = 2 };
// T_CANCEL: lifted without acting on it (palm): no click, no press-and-hold right-click.
enum TouchState : uint8_t { T_DOWN = 1, T_MOVE = 2, T_UP = 3, T_CANCEL = 4 };

#pragma pack(push, 1)
struct Hello {
    uint32_t version, screenW, screenH, refreshHz;
};
// Follows Hello from protocol v2 on: stream settings chosen in the tablet app. 0 = host default.
struct HelloSettings {
    uint32_t codec;        // CODEC_PREF_*
    uint32_t fps;          // virtual monitor / encoder refresh rate
    uint32_t bitrateKbps;
    uint32_t scalePct;     // virtual monitor resolution in % of the tablet's (100, 75, 50)
    uint32_t caps;         // CAP_* bits: what the tablet can do
};
enum : uint32_t { CODEC_PREF_AUTO = 0, CODEC_PREF_H264 = 1, CODEC_PREF_HEVC = 2 };
enum : uint32_t { CAP_HEVC = 1 };
struct PenMsg {
    uint8_t action, buttons;
    float x, y, pressure, tiltX, tiltY, rotation;
    uint64_t timeNs;
};
struct TouchPt {
    uint32_t id;
    uint8_t state;
    float x, y;
};
#pragma pack(pop)

static_assert(sizeof(PenMsg) == 34);
static_assert(sizeof(TouchPt) == 13);

}  // namespace proto
