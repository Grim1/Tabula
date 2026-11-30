#pragma once
#include "common.h"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>

#include <functional>
#include <vector>

// GPU colour conversion + scaling: BGRA desktop texture -> NV12 texture (D3D11 video processor).
class NV12Converter {
public:
    bool init(ID3D11Device* dev, int inW, int inH, int outW, int outH);
    bool convert(ID3D11Texture2D* bgra, ID3D11Texture2D* nv12);

private:
    ComPtr<ID3D11VideoDevice> vdev_;
    ComPtr<ID3D11VideoContext> vctx_;
    ComPtr<ID3D11VideoProcessorEnumerator> enum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    struct InView { ID3D11Texture2D* tex; ComPtr<ID3D11VideoProcessorInputView> v; };
    struct OutView { ID3D11Texture2D* tex; ComPtr<ID3D11VideoProcessorOutputView> v; };
    std::vector<InView> inViews_;
    std::vector<OutView> outViews_;
};

struct EncoderConfig {
    int width = 0, height = 0;
    int fps = 60;
    int bitrateKbps = 30000;
    bool hevc = false;
};

// Hardware H.264/HEVC encoder through Media Foundation (NVENC / AMF / QuickSync MFTs are async).
class HwEncoder {
public:
    using OutputFn = std::function<void(const uint8_t* data, size_t size, bool keyframe, int64_t ptsUs)>;

    ~HwEncoder();
    bool init(ID3D11Device* dev, const EncoderConfig& cfg);

    // Handle pending encoder events. If block is true, waits for at least one event.
    // Returns false on a fatal encoder error.
    bool pump(bool block, const OutputFn& onOutput);

    // True when the encoder has asked for another input frame.
    bool wantsInput() const { return needInput_ > 0; }

    // Submit an NV12 texture (must stay untouched until the encoder is done with it).
    bool encode(ID3D11Texture2D* nv12, int64_t ptsUs, bool forceKeyframe);

    // NV12 texture pool sized for the encoder pipeline depth.
    ID3D11Texture2D* nextSurface();

private:
    bool drainOutput(const OutputFn& onOutput);

    ComPtr<ID3D11Device> dev_;
    ComPtr<IMFDXGIDeviceManager> devManager_;
    UINT resetToken_ = 0;
    ComPtr<IMFTransform> mft_;
    ComPtr<IMFMediaEventGenerator> events_;
    ComPtr<ICodecAPI> codecApi_;
    DWORD inStream_ = 0, outStream_ = 0;
    bool providesSamples_ = true;
    DWORD outBufSize_ = 0;
    int needInput_ = 0;
    EncoderConfig cfg_;
    std::vector<ComPtr<ID3D11Texture2D>> pool_;
    size_t poolIdx_ = 0;
    std::vector<uint8_t> outScratch_;
};
