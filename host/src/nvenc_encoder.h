#pragma once
#include "encoder.h"

#include <memory>
#include <vector>

// NVIDIA NVENC used directly (nvEncodeAPI64.dll from the graphics driver), bypassing Media Foundation.
// Gives exact control the MF wrapper ignores: a VBV cap so one frame can't balloon to 500+ KB on a full-screen
// change, ultra-low-latency tuning, and synchronous one-in/one-out encoding.
class NvEncoder : public VideoEncoder {
public:
    NvEncoder();
    ~NvEncoder() override;
    // Returns false (quietly, with a log line) if there is no usable NVIDIA encoder; the caller falls back.
    bool init(ID3D11Device* dev, const EncoderConfig& cfg);

    bool pump(bool block, const OutputFn& onOutput) override;
    bool wantsInput() const override { return true; }
    bool encode(ID3D11Texture2D* nv12, int64_t ptsUs, bool forceKeyframe) override;
    ID3D11Texture2D* nextSurface() override;
    const char* name() const override { return name_; }

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
    const char* name_ = "NVENC";
};
