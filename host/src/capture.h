#pragma once
#include "common.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <vector>

struct CursorUpdate {
    bool posChanged = false;
    int x = 0, y = 0;
    bool visible = false;
    bool shapeChanged = false;
    int w = 0, h = 0, hotX = 0, hotY = 0;
    std::vector<uint32_t> argb;  // w*h, 0xAARRGGBB
};

// Desktop Duplication of one monitor. Copies each new frame into an owned BGRA texture.
class DesktopCapture {
public:
    bool init(ID3D11Device* dev, IDXGIOutput1* output);

    // Waits up to timeoutMs for a desktop update.
    //  S_OK                     : something changed (see imageUpdated / cursor)
    //  DXGI_ERROR_WAIT_TIMEOUT  : nothing changed
    //  DXGI_ERROR_ACCESS_LOST   : duplication must be re-created (mode change, UAC, ...)
    HRESULT acquire(UINT timeoutMs, bool& imageUpdated, CursorUpdate& cursor);
    bool reinit();

    ID3D11Texture2D* frame() const { return frame_.Get(); }
    int width() const { return w_; }
    int height() const { return h_; }

private:
    void convertShape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info, CursorUpdate& out);

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGIOutput1> output_;
    ComPtr<IDXGIOutputDuplication> dupl_;
    ComPtr<ID3D11Texture2D> frame_;
    std::vector<uint8_t> shapeBuf_;
    int w_ = 0, h_ = 0;
    bool lastVisible_ = false;
    int lastX_ = -1, lastY_ = -1;
};
