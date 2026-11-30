#include "capture.h"

bool DesktopCapture::init(ID3D11Device* dev, IDXGIOutput1* output) {
    dev_ = dev;
    output_ = output;
    dev_->GetImmediateContext(&ctx_);
    return reinit();
}

bool DesktopCapture::reinit() {
    dupl_.Reset();
    // Retry for a bit: duplication is unavailable while e.g. the secure desktop is shown.
    HRESULT hr = E_FAIL;
    for (int i = 0; i < 50; i++) {
        hr = output_->DuplicateOutput(dev_.Get(), &dupl_);
        if (SUCCEEDED(hr)) break;
        Sleep(100);
    }
    if (FAILED(hr)) {
        LOG("DuplicateOutput failed: 0x%08lX", hr);
        return false;
    }
    DXGI_OUTDUPL_DESC dd;
    dupl_->GetDesc(&dd);
    if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
        LOG("warning: rotated monitors are not handled yet (rotation=%d)", dd.Rotation);

    if (!frame_ || (int)dd.ModeDesc.Width != w_ || (int)dd.ModeDesc.Height != h_) {
        w_ = (int)dd.ModeDesc.Width;
        h_ = (int)dd.ModeDesc.Height;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w_;
        td.Height = h_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        frame_.Reset();
        HR_CHECK(dev_->CreateTexture2D(&td, nullptr, &frame_));
    }
    lastX_ = lastY_ = -1;
    return true;
}

HRESULT DesktopCapture::acquire(UINT timeoutMs, bool& imageUpdated, CursorUpdate& cursor) {
    imageUpdated = false;
    cursor.posChanged = cursor.shapeChanged = false;
    if (!dupl_) return DXGI_ERROR_ACCESS_LOST;

    DXGI_OUTDUPL_FRAME_INFO fi{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = dupl_->AcquireNextFrame(timeoutMs, &fi, &res);
    if (FAILED(hr)) return hr;

    desktopFrames_ += fi.AccumulatedFrames;
    if (fi.LastPresentTime.QuadPart != 0 && fi.AccumulatedFrames > 0) {
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(res.As(&tex))) {
            ctx_->CopyResource(frame_.Get(), tex.Get());
            imageUpdated = true;
            static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
            presentUs_ = (int64_t)(fi.LastPresentTime.QuadPart * 1000000 / f.QuadPart);
        }
    }

    if (fi.LastMouseUpdateTime.QuadPart != 0) {
        bool vis = fi.PointerPosition.Visible != FALSE;
        int x = fi.PointerPosition.Position.x, y = fi.PointerPosition.Position.y;
        if (vis != lastVisible_ || x != lastX_ || y != lastY_) {
            cursor.posChanged = true;
            cursor.visible = vis;
            cursor.x = x;
            cursor.y = y;
            lastVisible_ = vis;
            lastX_ = x;
            lastY_ = y;
        }
    }

    if (fi.PointerShapeBufferSize > 0) {
        if (shapeBuf_.size() < fi.PointerShapeBufferSize) shapeBuf_.resize(fi.PointerShapeBufferSize);
        UINT used = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
        if (SUCCEEDED(dupl_->GetFramePointerShape((UINT)shapeBuf_.size(), shapeBuf_.data(), &used, &si)))
            convertShape(si, cursor);
    }

    dupl_->ReleaseFrame();
    return S_OK;
}

void DesktopCapture::convertShape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& si, CursorUpdate& out) {
    const uint8_t* src = shapeBuf_.data();
    int w = (int)si.Width;
    int h = (int)si.Height;
    if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) h /= 2;  // AND mask on top, XOR below
    if (w <= 0 || h <= 0 || w > 512 || h > 512) return;

    out.shapeChanged = true;
    out.w = w;
    out.h = h;
    out.hotX = (int)si.HotSpot.x;
    out.hotY = (int)si.HotSpot.y;
    out.argb.assign((size_t)w * h, 0);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint32_t px = 0;
            if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                bool andBit = (src[y * si.Pitch + x / 8] >> (7 - x % 8)) & 1;
                bool xorBit = (src[(y + h) * si.Pitch + x / 8] >> (7 - x % 8)) & 1;
                if (!andBit) px = xorBit ? 0xFFFFFFFF : 0xFF000000;
                else if (xorBit) px = 0xFF000000;  // "invert screen": approximate with black
            } else {
                uint32_t c = *(const uint32_t*)(src + y * si.Pitch + x * 4);  // BGRA in memory = 0xAARRGGBB
                if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                    px = c;
                } else {  // MASKED_COLOR: alpha byte is a mask (0 = replace, 0xFF = XOR with screen)
                    uint32_t rgb = c & 0x00FFFFFF;
                    if ((c >> 24) == 0) px = 0xFF000000 | rgb;
                    else px = rgb ? 0xFF000000 : 0;  // XOR pixels: show non-zero ones as black
                }
            }
            out.argb[(size_t)y * w + x] = px;
        }
    }
}
