#include "nvenc_encoder.h"

#include <cstring>

#include "../third_party/nvenc/nvEncodeAPI.h"

struct NvEncoder::Impl {
    HMODULE dll = nullptr;
    NV_ENCODE_API_FUNCTION_LIST fn{};
    void* enc = nullptr;
    EncoderConfig cfg;
    ComPtr<ID3D11Device> dev;
    struct Surface {
        ComPtr<ID3D11Texture2D> tex;
        NV_ENC_REGISTERED_PTR reg = nullptr;
    };
    std::vector<Surface> pool;
    size_t poolIdx = 0;
    NV_ENC_OUTPUT_PTR bitstream = nullptr;
    struct Out {
        std::vector<uint8_t> data;
        bool key;
        int64_t pts;
    };
    std::vector<Out> ready;  // encoded frames not yet handed out by pump()

    ~Impl() {
        if (enc) {
            for (auto& s : pool)
                if (s.reg) fn.nvEncUnregisterResource(enc, s.reg);
            if (bitstream) fn.nvEncDestroyBitstreamBuffer(enc, bitstream);
            fn.nvEncDestroyEncoder(enc);
        }
        if (dll) FreeLibrary(dll);
    }
};

#define NV_CHECK(expr)                                                                   \
    do {                                                                                 \
        NVENCSTATUS st_ = (expr);                                                        \
        if (st_ != NV_ENC_SUCCESS) {                                                     \
            LOG("NVENC: %s failed: %d %s", #expr, (int)st_,                              \
                p_->enc ? p_->fn.nvEncGetLastErrorString(p_->enc) : "");                 \
            return false;                                                                \
        }                                                                                \
    } while (0)

NvEncoder::NvEncoder() = default;
NvEncoder::~NvEncoder() = default;

bool NvEncoder::init(ID3D11Device* dev, const EncoderConfig& cfg) {
    p_ = std::make_unique<Impl>();
    p_->cfg = cfg;
    p_->dev = dev;
    p_->dll = LoadLibraryW(L"nvEncodeAPI64.dll");
    if (!p_->dll) {
        LOG("NVENC: nvEncodeAPI64.dll not found (no NVIDIA driver)");
        return false;
    }
    using GetMaxVer = NVENCSTATUS(NVENCAPI*)(uint32_t*);
    using CreateInst = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto getMax = (GetMaxVer)GetProcAddress(p_->dll, "NvEncodeAPIGetMaxSupportedVersion");
    auto create = (CreateInst)GetProcAddress(p_->dll, "NvEncodeAPICreateInstance");
    uint32_t maxVer = 0;
    if (!getMax || !create || getMax(&maxVer) != NV_ENC_SUCCESS) return false;
    if (maxVer < ((NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION)) {
        LOG("NVENC: driver supports API %u.%u, need %u.%u (update the NVIDIA driver)", maxVer >> 4, maxVer & 15,
            NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
        return false;
    }
    p_->fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    NV_CHECK(create(&p_->fn));

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS op{};
    op.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    op.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    op.device = dev;
    op.apiVersion = NVENCAPI_VERSION;
    NVENCSTATUS st = p_->fn.nvEncOpenEncodeSessionEx(&op, &p_->enc);
    if (st != NV_ENC_SUCCESS) {
        LOG("NVENC: cannot open an encode session on this GPU (%d)", (int)st);
        p_->enc = nullptr;
        return false;
    }

    const GUID codec = cfg.hevc ? NV_ENC_CODEC_HEVC_GUID : NV_ENC_CODEC_H264_GUID;
    const GUID preset = NV_ENC_PRESET_P1_GUID;  // fastest; quality comes from the bitrate at these sizes
    const NV_ENC_TUNING_INFO tuning = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    NV_ENC_PRESET_CONFIG pc{};
    pc.version = NV_ENC_PRESET_CONFIG_VER;
    pc.presetCfg.version = NV_ENC_CONFIG_VER;
    NV_CHECK(p_->fn.nvEncGetEncodePresetConfigEx(p_->enc, codec, preset, tuning, &pc));
    NV_ENC_CONFIG ec = pc.presetCfg;

    const uint32_t bps = (uint32_t)cfg.bitrateKbps * 1000;
    const uint32_t fps = (uint32_t)std::max(cfg.fps, 1);
    ec.gopLength = NVENC_INFINITE_GOPLENGTH;  // keyframes only on request (tablet connects / recovers)
    ec.frameIntervalP = 1;                    // no B-frames
    ec.rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    ec.rcParams.averageBitRate = bps;
    ec.rcParams.maxBitRate = bps;
    if (cfg.vbvFrames > 0) {
        // Caps the size of any single frame to about vbvFrames frames' worth of bits.
        ec.rcParams.vbvBufferSize = (uint32_t)((uint64_t)bps * cfg.vbvFrames / fps);
        ec.rcParams.vbvInitialDelay = ec.rcParams.vbvBufferSize;
    }
    ec.rcParams.zeroReorderDelay = 1;
    ec.rcParams.lowDelayKeyFrameScale = 1;  // keyframes no larger than other frames' budget allows

    if (cfg.hevc) {
        auto& h = ec.encodeCodecConfig.hevcConfig;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.repeatSPSPPS = 1;  // every keyframe is self-contained
        h.hevcVUIParameters.videoSignalTypePresentFlag = 1;
        h.hevcVUIParameters.videoFullRangeFlag = 0;
        h.hevcVUIParameters.colourDescriptionPresentFlag = 1;
        h.hevcVUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        h.hevcVUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        h.hevcVUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    } else {
        auto& h = ec.encodeCodecConfig.h264Config;
        h.idrPeriod = NVENC_INFINITE_GOPLENGTH;
        h.repeatSPSPPS = 1;
        h.h264VUIParameters.videoSignalTypePresentFlag = 1;
        h.h264VUIParameters.videoFullRangeFlag = 0;
        h.h264VUIParameters.colourDescriptionPresentFlag = 1;
        h.h264VUIParameters.colourPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
        h.h264VUIParameters.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
        h.h264VUIParameters.colourMatrix = NV_ENC_VUI_MATRIX_COEFFS_BT709;
    }

    NV_ENC_INITIALIZE_PARAMS ip{};
    ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
    ip.encodeGUID = codec;
    ip.presetGUID = preset;
    ip.tuningInfo = tuning;
    ip.encodeWidth = ip.darWidth = cfg.width;
    ip.encodeHeight = ip.darHeight = cfg.height;
    ip.frameRateNum = fps;
    ip.frameRateDen = 1;
    ip.enablePTD = 1;
    ip.enableEncodeAsync = 0;  // synchronous: one frame in, its bitstream out
    // Split-frame encoding: GPUs with several NVENC engines encode strips of one frame in parallel. The driver's
    // default only does that at 4K-ish sizes; forced, 2800x1752 HEVC on an RTX 5070 Ti goes 2.9 -> 2.0 ms per
    // frame. HEVC/AV1 only; with one engine it quietly stays one strip. TD_SPLIT=0 turns it off (A/B tests).
    const char* splitEnv = std::getenv("TD_SPLIT");
    ip.splitEncodeMode = (splitEnv && atoi(splitEnv) == 0) ? NV_ENC_SPLIT_DISABLE_MODE
                         : cfg.hevc                          ? NV_ENC_SPLIT_AUTO_FORCED_MODE
                                                              : NV_ENC_SPLIT_AUTO_MODE;
    ip.encodeConfig = &ec;
    NV_CHECK(p_->fn.nvEncInitializeEncoder(p_->enc, &ip));

    // NV12 input surfaces (written by the D3D11 video processor), registered with NVENC once.
    D3D11_TEXTURE2D_DESC td{};
    td.Width = cfg.width;
    td.Height = cfg.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    for (int i = 0; i < 3; i++) {
        Impl::Surface s;
        HR_CHECK(dev->CreateTexture2D(&td, nullptr, &s.tex));
        NV_ENC_REGISTER_RESOURCE rr{};
        rr.version = NV_ENC_REGISTER_RESOURCE_VER;
        rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        rr.width = cfg.width;
        rr.height = cfg.height;
        rr.resourceToRegister = s.tex.Get();
        rr.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        rr.bufferUsage = NV_ENC_INPUT_IMAGE;
        NV_CHECK(p_->fn.nvEncRegisterResource(p_->enc, &rr));
        s.reg = rr.registeredResource;
        p_->pool.push_back(std::move(s));
    }
    NV_ENC_CREATE_BITSTREAM_BUFFER cb{};
    cb.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    NV_CHECK(p_->fn.nvEncCreateBitstreamBuffer(p_->enc, &cb));
    p_->bitstream = cb.bitstreamBuffer;

    name_ = cfg.hevc ? "NVENC HEVC (direct)" : "NVENC H.264 (direct)";
    LOG("encoder: %s, P1 ultra-low-latency, CBR, VBV %d frame(s)", name_, cfg.vbvFrames);
    return true;
}

ID3D11Texture2D* NvEncoder::nextSurface() {
    p_->poolIdx = (p_->poolIdx + 1) % p_->pool.size();
    return p_->pool[p_->poolIdx].tex.Get();
}

bool NvEncoder::encode(ID3D11Texture2D* nv12, int64_t ptsUs, bool forceKeyframe) {
    Impl::Surface* surf = nullptr;
    for (auto& s : p_->pool)
        if (s.tex.Get() == nv12) surf = &s;
    if (!surf) return false;

    NV_ENC_MAP_INPUT_RESOURCE mr{};
    mr.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mr.registeredResource = surf->reg;
    NV_CHECK(p_->fn.nvEncMapInputResource(p_->enc, &mr));

    NV_ENC_PIC_PARAMS pp{};
    pp.version = NV_ENC_PIC_PARAMS_VER;
    pp.inputBuffer = mr.mappedResource;
    pp.bufferFmt = mr.mappedBufferFmt;
    pp.inputWidth = p_->cfg.width;
    pp.inputHeight = p_->cfg.height;
    pp.outputBitstream = p_->bitstream;
    pp.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pp.inputTimeStamp = (uint64_t)ptsUs;
    if (forceKeyframe) pp.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    NVENCSTATUS st = p_->fn.nvEncEncodePicture(p_->enc, &pp);
    if (st != NV_ENC_SUCCESS) {
        p_->fn.nvEncUnmapInputResource(p_->enc, mr.mappedResource);
        LOG("NVENC: encode failed: %d %s", (int)st, p_->fn.nvEncGetLastErrorString(p_->enc));
        return false;
    }

    NV_ENC_LOCK_BITSTREAM lb{};
    lb.version = NV_ENC_LOCK_BITSTREAM_VER;
    lb.outputBitstream = p_->bitstream;
    st = p_->fn.nvEncLockBitstream(p_->enc, &lb);  // waits for this frame
    if (st == NV_ENC_SUCCESS) {
        const uint8_t* d = (const uint8_t*)lb.bitstreamBufferPtr;
        bool key = lb.pictureType == NV_ENC_PIC_TYPE_IDR || lb.pictureType == NV_ENC_PIC_TYPE_I;
        p_->ready.push_back({std::vector<uint8_t>(d, d + lb.bitstreamSizeInBytes), key, (int64_t)lb.outputTimeStamp});
        p_->fn.nvEncUnlockBitstream(p_->enc, p_->bitstream);
    }
    p_->fn.nvEncUnmapInputResource(p_->enc, mr.mappedResource);
    if (st != NV_ENC_SUCCESS) {
        LOG("NVENC: lock bitstream failed: %d", (int)st);
        return false;
    }
    return true;
}

bool NvEncoder::pump(bool, const OutputFn& onOutput) {
    for (auto& o : p_->ready) onOutput(o.data.data(), o.data.size(), o.key, o.pts);
    p_->ready.clear();
    return true;
}
