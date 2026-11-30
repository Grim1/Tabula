#pragma once
#include "common.h"

#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <strmif.h>

#include <functional>
#include <memory>
#include <string>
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
    int vbvFrames = 3;  // max size of one frame, in average frames' worth of bits (0 = encoder default)
};

// Common interface of the encoder backends.
class VideoEncoder {
public:
    using OutputFn = std::function<void(const uint8_t* data, size_t size, bool keyframe, int64_t ptsUs)>;
    virtual ~VideoEncoder() = default;

    // Hand finished frames to onOutput. If block is true, waits for encoder activity first.
    // Returns false on a fatal encoder error.
    virtual bool pump(bool block, const OutputFn& onOutput) = 0;
    // True when the encoder can take another input frame.
    virtual bool wantsInput() const = 0;
    // Submit an NV12 texture from nextSurface() (must stay untouched until the encoder is done with it).
    virtual bool encode(ID3D11Texture2D* nv12, int64_t ptsUs, bool forceKeyframe) = 0;
    // NV12 texture pool sized for the encoder pipeline depth.
    virtual ID3D11Texture2D* nextSurface() = 0;
    virtual const char* name() const = 0;
};

enum class EncoderBackend { Auto, NvEnc, MediaFoundation };

// Auto: NVENC directly if available, else the Media Foundation hardware encoder (NVIDIA, AMD or Intel).
std::unique_ptr<VideoEncoder> createEncoder(ID3D11Device* dev, const EncoderConfig& cfg, EncoderBackend backend);

// Hardware H.264/HEVC encoder through Media Foundation (NVENC / AMF / QuickSync MFTs are async).
class HwEncoder : public VideoEncoder {
public:
    ~HwEncoder() override;
    bool init(ID3D11Device* dev, const EncoderConfig& cfg);

    bool pump(bool block, const OutputFn& onOutput) override;
    bool wantsInput() const override { return needInput_ > 0; }
    bool encode(ID3D11Texture2D* nv12, int64_t ptsUs, bool forceKeyframe) override;
    ID3D11Texture2D* nextSurface() override;
    const char* name() const override { return name_.c_str(); }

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
    std::string name_ = "Media Foundation";
};
