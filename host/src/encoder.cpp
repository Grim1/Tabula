#include "encoder.h"
#include "nvenc_encoder.h"

#include <mferror.h>
// codecapi.h GUIDs are only declared by default; define them in this translation unit.
#include <initguid.h>
#include <codecapi.h>

// ====================================================================== NV12Converter

bool NV12Converter::init(ID3D11Device* dev, int inW, int inH, int outW, int outH) {
    ComPtr<ID3D11DeviceContext> ctx;
    dev->GetImmediateContext(&ctx);
    HR_CHECK(dev->QueryInterface(IID_PPV_ARGS(&vdev_)));
    HR_CHECK(ctx.As(&vctx_));

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = {60, 1};
    cd.InputWidth = inW;
    cd.InputHeight = inH;
    cd.OutputFrameRate = {60, 1};
    cd.OutputWidth = outW;
    cd.OutputHeight = outH;
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    HR_CHECK(vdev_->CreateVideoProcessorEnumerator(&cd, &enum_));
    HR_CHECK(vdev_->CreateVideoProcessor(enum_.Get(), 0, &vp_));

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
    in.RGB_Range = 0;  // full range RGB
    in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
    out.YCbCr_Matrix = 1;  // BT.709
    out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    vctx_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &in);
    vctx_->VideoProcessorSetOutputColorSpace(vp_.Get(), &out);
    vctx_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
    vctx_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

    RECT src{0, 0, inW, inH}, dst{0, 0, outW, outH};
    vctx_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &src);
    vctx_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dst);
    vctx_->VideoProcessorSetOutputTargetRect(vp_.Get(), TRUE, &dst);
    return true;
}

bool NV12Converter::convert(ID3D11Texture2D* bgra, ID3D11Texture2D* nv12) {
    ID3D11VideoProcessorInputView* iv = nullptr;
    for (auto& v : inViews_)
        if (v.tex == bgra) iv = v.v.Get();
    if (!iv) {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC d{};
        d.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorInputView> v;
        HR_CHECK(vdev_->CreateVideoProcessorInputView(bgra, enum_.Get(), &d, &v));
        inViews_.push_back({bgra, v});
        iv = v.Get();
    }
    ID3D11VideoProcessorOutputView* ov = nullptr;
    for (auto& v : outViews_)
        if (v.tex == nv12) ov = v.v.Get();
    if (!ov) {
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC d{};
        d.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11VideoProcessorOutputView> v;
        HR_CHECK(vdev_->CreateVideoProcessorOutputView(nv12, enum_.Get(), &d, &v));
        outViews_.push_back({nv12, v});
        ov = v.Get();
    }
    D3D11_VIDEO_PROCESSOR_STREAM st{};
    st.Enable = TRUE;
    st.pInputSurface = iv;
    HR_CHECK(vctx_->VideoProcessorBlt(vp_.Get(), ov, 0, 1, &st));
    return true;
}

// ====================================================================== HwEncoder

namespace {

void setU32(ICodecAPI* api, const GUID& key, ULONG val, const char* name) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = val;
    HRESULT hr = api->SetValue(&key, &v);
    if (FAILED(hr)) LOG("  encoder: %s not supported (0x%08lX)", name, hr);
}

void setBool(ICodecAPI* api, const GUID& key, bool val, const char* name) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = val ? VARIANT_TRUE : VARIANT_FALSE;
    HRESULT hr = api->SetValue(&key, &v);
    if (FAILED(hr)) LOG("  encoder: %s not supported (0x%08lX)", name, hr);
}

}  // namespace

HwEncoder::~HwEncoder() {
    if (mft_) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
    }
    ComPtr<IMFShutdown> sd;
    if (mft_ && SUCCEEDED(mft_.As(&sd))) sd->Shutdown();
}

bool HwEncoder::init(ID3D11Device* dev, const EncoderConfig& cfg) {
    dev_ = dev;
    cfg_ = cfg;
    const GUID outFmt = cfg.hevc ? MFVideoFormat_HEVC : MFVideoFormat_H264;

    // ---- find a hardware encoder MFT
    MFT_REGISTER_TYPE_INFO inInfo{MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO outInfo{MFMediaType_Video, outFmt};
    IMFActivate** acts = nullptr;
    UINT32 n = 0;
    HR_CHECK(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER,
                       &inInfo, &outInfo, &acts, &n));
    if (n == 0) {
        LOG("no hardware %s encoder found", cfg.hevc ? "HEVC" : "H.264");
        return false;
    }
    for (UINT32 i = 0; i < n && !mft_; i++) {
        WCHAR name[256] = L"?";
        acts[i]->GetString(MFT_FRIENDLY_NAME_Attribute, name, 256, nullptr);
        if (SUCCEEDED(acts[i]->ActivateObject(IID_PPV_ARGS(&mft_)))) {
            LOG("encoder: %ls (Media Foundation)", name);
            char n8[256];
            WideCharToMultiByte(CP_UTF8, 0, name, -1, n8, sizeof(n8), nullptr, nullptr);
            name_ = std::string(n8) + " (Media Foundation)";
        }
    }
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    if (!mft_) {
        LOG("could not activate any hardware encoder");
        return false;
    }

    ComPtr<IMFAttributes> attrs;
    HR_CHECK(mft_->GetAttributes(&attrs));
    UINT32 isAsync = 0;
    attrs->GetUINT32(MF_TRANSFORM_ASYNC, &isAsync);
    if (!isAsync) {
        LOG("encoder MFT is synchronous; only async hardware MFTs are supported for now");
        return false;
    }
    HR_CHECK(attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE));
    attrs->SetUINT32(MF_LOW_LATENCY, TRUE);
    HR_CHECK(mft_.As(&events_));
    HR_CHECK(mft_.As(&codecApi_));

    HRESULT hr = mft_->GetStreamIDs(1, &inStream_, 1, &outStream_);
    if (hr == E_NOTIMPL) inStream_ = outStream_ = 0;

    // ---- D3D11 device sharing: the encoder reads our NV12 textures directly
    HR_CHECK(MFCreateDXGIDeviceManager(&resetToken_, &devManager_));
    HR_CHECK(devManager_->ResetDevice(dev, resetToken_));
    HR_CHECK(mft_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR)devManager_.Get()));

    // ---- low-latency encoder settings (set before media types: some encoders lock them after)
    setBool(codecApi_.Get(), CODECAPI_AVLowLatencyMode, true, "AVLowLatencyMode");
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR, "RateControlMode");
    setU32(codecApi_.Get(), CODECAPI_AVEncCommonMeanBitRate, (ULONG)cfg.bitrateKbps * 1000, "MeanBitRate");
    setU32(codecApi_.Get(), CODECAPI_AVEncMPVDefaultBPictureCount, 0, "BPictureCount");
    setU32(codecApi_.Get(), CODECAPI_AVEncMPVGOPSize, (ULONG)cfg.fps * 30, "GOPSize");
    // Rate-control buffer (VBV) in frames: caps how far one frame may overshoot the average size. Without a
    // cap, a full-screen change becomes one 500+ KB frame that takes ~40 ms to cross USB; with it the change is
    // spread over a few frames (briefly softer, then refined). TD_VBV overrides for experiments; 0 = encoder default.
    {
        int vbvFrames = cfg.vbvFrames;
        if (vbvFrames > 0)
            setU32(codecApi_.Get(), CODECAPI_AVEncCommonBufferSize,
                   (ULONG)((uint64_t)cfg.bitrateKbps * 1000 * vbvFrames / std::max(cfg.fps, 1)), "BufferSize");
    }
    // 0 = fastest encode, 100 = best quality. TD_SPEED overrides for experiments.
    if (const char* sp = std::getenv("TD_SPEED"))
        setU32(codecApi_.Get(), CODECAPI_AVEncCommonQualityVsSpeed, (ULONG)atoi(sp), "QualityVsSpeed");

    // ---- output type
    ComPtr<IMFMediaType> ot;
    HR_CHECK(MFCreateMediaType(&ot));
    ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    ot->SetGUID(MF_MT_SUBTYPE, outFmt);
    ot->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)cfg.bitrateKbps * 1000);
    MFSetAttributeSize(ot.Get(), MF_MT_FRAME_SIZE, cfg.width, cfg.height);
    MFSetAttributeRatio(ot.Get(), MF_MT_FRAME_RATE, cfg.fps, 1);
    MFSetAttributeRatio(ot.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    ot->SetUINT32(MF_MT_MPEG2_PROFILE, cfg.hevc ? (UINT32)eAVEncH265VProfile_Main_420_8 : (UINT32)eAVEncH264VProfile_High);
    ot->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
    ot->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
    ot->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
    ot->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
    HR_CHECK(mft_->SetOutputType(outStream_, ot.Get(), 0));

    // ---- input type
    ComPtr<IMFMediaType> it;
    HR_CHECK(MFCreateMediaType(&it));
    it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(it.Get(), MF_MT_FRAME_SIZE, cfg.width, cfg.height);
    MFSetAttributeRatio(it.Get(), MF_MT_FRAME_RATE, cfg.fps, 1);
    MFSetAttributeRatio(it.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    HR_CHECK(mft_->SetInputType(inStream_, it.Get(), 0));

    MFT_OUTPUT_STREAM_INFO osi{};
    HR_CHECK(mft_->GetOutputStreamInfo(outStream_, &osi));
    providesSamples_ = (osi.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
    outBufSize_ = osi.cbSize ? osi.cbSize : (DWORD)(cfg.width * cfg.height * 2);

    // ---- NV12 surface pool
    D3D11_TEXTURE2D_DESC td{};
    td.Width = cfg.width;
    td.Height = cfg.height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    for (int i = 0; i < 6; i++) {
        ComPtr<ID3D11Texture2D> t;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &t))) {
            td.BindFlags = D3D11_BIND_RENDER_TARGET;
            HR_CHECK(dev->CreateTexture2D(&td, nullptr, &t));
        }
        pool_.push_back(t);
    }

    HR_CHECK(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
    HR_CHECK(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
    return true;
}

ID3D11Texture2D* HwEncoder::nextSurface() {
    poolIdx_ = (poolIdx_ + 1) % pool_.size();
    return pool_[poolIdx_].Get();
}

bool HwEncoder::pump(bool block, const OutputFn& onOutput) {
    for (;;) {
        ComPtr<IMFMediaEvent> ev;
        HRESULT hr = events_->GetEvent(block ? 0 : MF_EVENT_FLAG_NO_WAIT, &ev);
        if (hr == MF_E_NO_EVENTS_AVAILABLE) return true;
        if (FAILED(hr)) {
            LOG("encoder GetEvent failed: 0x%08lX", hr);
            return false;
        }
        block = false;
        MediaEventType type = MEUnknown;
        ev->GetType(&type);
        switch (type) {
            case METransformNeedInput:
                needInput_++;
                break;
            case METransformHaveOutput:
                if (!drainOutput(onOutput)) return false;
                break;
            case MEError: {
                HRESULT st = S_OK;
                ev->GetStatus(&st);
                LOG("encoder error event: 0x%08lX", st);
                return false;
            }
            default:
                break;
        }
    }
}

bool HwEncoder::drainOutput(const OutputFn& onOutput) {
    MFT_OUTPUT_DATA_BUFFER ob{};
    ob.dwStreamID = outStream_;
    ComPtr<IMFSample> own;
    if (!providesSamples_) {
        ComPtr<IMFMediaBuffer> b;
        HR_CHECK(MFCreateSample(&own));
        HR_CHECK(MFCreateMemoryBuffer(outBufSize_, &b));
        own->AddBuffer(b.Get());
        ob.pSample = own.Get();
    }
    DWORD status = 0;
    HRESULT hr = mft_->ProcessOutput(0, 1, &ob, &status);
    if (ob.pEvents) ob.pEvents->Release();

    if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
        ComPtr<IMFMediaType> t;
        HR_CHECK(mft_->GetOutputAvailableType(outStream_, 0, &t));
        HR_CHECK(mft_->SetOutputType(outStream_, t.Get(), 0));
        return true;
    }
    if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
    if (FAILED(hr)) {
        LOG("ProcessOutput failed: 0x%08lX", hr);
        return false;
    }

    IMFSample* s = ob.pSample;
    if (s) {
        ComPtr<IMFMediaBuffer> buf;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(&buf))) {
            BYTE* data = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                UINT32 key = MFGetAttributeUINT32(s, MFSampleExtension_CleanPoint, 0);
                LONGLONG t = 0;
                s->GetSampleTime(&t);
                onOutput(data, len, key != 0, t / 10);
                buf->Unlock();
            }
        }
        if (providesSamples_) s->Release();
    }
    return true;
}

bool HwEncoder::encode(ID3D11Texture2D* nv12, int64_t ptsUs, bool forceKeyframe) {
    if (forceKeyframe) setU32(codecApi_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1, "ForceKeyFrame");

    ComPtr<IMFMediaBuffer> buf;
    HR_CHECK(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12, 0, FALSE, &buf));
    ComPtr<IMF2DBuffer> b2;
    if (SUCCEEDED(buf.As(&b2))) {
        DWORD len = 0;
        if (SUCCEEDED(b2->GetContiguousLength(&len))) buf->SetCurrentLength(len);
    }
    ComPtr<IMFSample> s;
    HR_CHECK(MFCreateSample(&s));
    HR_CHECK(s->AddBuffer(buf.Get()));
    s->SetSampleTime(ptsUs * 10);
    s->SetSampleDuration(10000000LL / cfg_.fps);
    HR_CHECK(mft_->ProcessInput(inStream_, s.Get(), 0));
    needInput_--;
    return true;
}

// ====================================================================== backend selection

std::unique_ptr<VideoEncoder> createEncoder(ID3D11Device* dev, const EncoderConfig& cfg, EncoderBackend backend) {
    if (backend != EncoderBackend::MediaFoundation) {
        auto nv = std::make_unique<NvEncoder>();
        if (nv->init(dev, cfg)) return nv;
        if (backend == EncoderBackend::NvEnc) return nullptr;
        LOG("NVENC not available; using the Media Foundation encoder");
    }
    auto mf = std::make_unique<HwEncoder>();
    if (mf->init(dev, cfg)) return mf;
    return nullptr;
}
