// Tabula host: streams a Windows monitor to an Android tablet over USB
// and injects the tablet's pen / touch input back into Windows.
#include "common.h"

#include <ws2tcpip.h>
#include <dxgi1_2.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <mfapi.h>
#include <timeapi.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "capture.h"
#include "encoder.h"
#include "inject.h"
#include "protocol.h"
#include "app.h"
#include "tray.h"
#include "usb_link.h"
#include "virtual_monitor.h"

// Performance stats every 2 s with --console or TD_STATS=1; otherwise one line per 30 s (keeps the log small).
bool g_verboseStats = false;

namespace {

struct Options {
    int display = -1;  // index from --list; -1 = auto
    int encW = 0, encH = 0;
    int fps = 0;  // 0 = monitor refresh rate
    int bitrateKbps = 40000;
    bool hevc = false;
    bool codecSet = false, bitrateSet = false;  // given on the command line (overrides the tablet's settings)
    bool encoderSet = false, transportSet = false, serialSet = false;  // override the tray's PC settings
    bool console = false, noTray = false;
    bool adb = true;
    bool virtualMonitor = true;
    enum class Transport { Auto, Usb, Adb } transport = Transport::Auto;
    EncoderBackend encoder = EncoderBackend::Auto;
    int vbvFrames = 3;
    bool list = false;
    bool penTest = false;
    int penMonitor = 0;
};

struct OutputInfo {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput1> output;
    DXGI_OUTPUT_DESC desc{};
    std::wstring adapterName;
    int hz = 60;
    bool primary = false;
};

std::vector<OutputInfo> enumerateOutputs() {
    std::vector<OutputInfo> res;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return res;
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; f->EnumAdapters1(ai, &a) != DXGI_ERROR_NOT_FOUND; ai++, a.Reset()) {
        DXGI_ADAPTER_DESC1 ad;
        a->GetDesc1(&ad);
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; a->EnumOutputs(oi, &o) != DXGI_ERROR_NOT_FOUND; oi++, o.Reset()) {
            OutputInfo info;
            info.adapter = a;
            if (FAILED(o.As(&info.output))) continue;
            o->GetDesc(&info.desc);
            if (!info.desc.AttachedToDesktop) continue;
            info.adapterName = ad.Description;
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(info.desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
                info.hz = (int)dm.dmDisplayFrequency;
            info.primary = info.desc.DesktopCoordinates.left == 0 && info.desc.DesktopCoordinates.top == 0;
            res.push_back(info);
        }
    }
    return res;
}

void printOutputs(const std::vector<OutputInfo>& outs) {
    for (size_t i = 0; i < outs.size(); i++) {
        const RECT& r = outs[i].desc.DesktopCoordinates;
        LOG("  [%zu] %ls  %ldx%ld @ %dHz  at (%ld,%ld)%s  on %ls", i, outs[i].desc.DeviceName, r.right - r.left,
            r.bottom - r.top, outs[i].hz, r.left, r.top, outs[i].primary ? "  [primary]" : "",
            outs[i].adapterName.c_str());
    }
}

// Auto-pick: a monitor whose resolution equals the tablet's, else the smallest non-primary one.
int pickOutput(const std::vector<OutputInfo>& outs, const proto::Hello& h) {
    for (size_t i = 0; i < outs.size(); i++) {
        const RECT& r = outs[i].desc.DesktopCoordinates;
        if ((uint32_t)(r.right - r.left) == h.screenW && (uint32_t)(r.bottom - r.top) == h.screenH) return (int)i;
    }
    int best = -1;
    long bestArea = 0;
    for (size_t i = 0; i < outs.size(); i++) {
        if (outs[i].primary) continue;
        const RECT& r = outs[i].desc.DesktopCoordinates;
        long area = (r.right - r.left) * (r.bottom - r.top);
        if (best < 0 || area < bestArea) best = (int)i, bestArea = area;
    }
    return best >= 0 ? best : 0;
}

// ---------------------------------------------------------------------------------------------

class Connection {
public:
    explicit Connection(SOCKET s) : s_(s) {}
    ~Connection() { closesocket(s_); }

    bool send(uint8_t type, const void* a, uint32_t na, const void* b = nullptr, uint32_t nb = 0) {
        std::lock_guard<std::mutex> lk(mu_);
        if (dead_) return false;
        uint8_t hdr[5];
        hdr[0] = type;
        uint32_t len = na + nb;
        std::memcpy(hdr + 1, &len, 4);
        WSABUF bufs[3] = {{5, (CHAR*)hdr}, {na, (CHAR*)a}, {nb, (CHAR*)b}};
        DWORD sent = 0;
        if (WSASend(s_, bufs, nb ? 3 : 2, &sent, 0, nullptr, nullptr) != 0 || sent != 5 + len) {
            dead_ = true;
            return false;
        }
        return true;
    }

    bool recvAll(void* p, size_t n) {
        char* c = (char*)p;
        while (n) {
            int r = recv(s_, c, (int)std::min<size_t>(n, 1 << 20), 0);
            if (r <= 0) return false;
            c += r;
            n -= r;
        }
        return true;
    }

    // Read one message. Returns false on disconnect.
    bool recvMsg(uint8_t& type, std::vector<uint8_t>& payload) {
        uint8_t hdr[5];
        if (!recvAll(hdr, 5)) return false;
        type = hdr[0];
        uint32_t len;
        std::memcpy(&len, hdr + 1, 4);
        if (len > (1u << 20)) return false;
        payload.resize(len);
        return len == 0 || recvAll(payload.data(), len);
    }

    void shutdownSocket() { shutdown(s_, SD_BOTH); }

private:
    SOCKET s_;
    std::mutex mu_;
    bool dead_ = false;
};

// ---- TD_MOTION_TEST=<seconds>: a window covering only the streamed monitor that scrolls dense text at the
// display refresh rate (worst realistic case for the encoder). Used to measure latency under motion.
LRESULT CALLBACK motionProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

void runMotionTest(RECT r, int seconds, std::atomic<bool>& running) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = motionProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TDMotionTest";
    RegisterClassW(&wc);
    int w = r.right - r.left, h = r.bottom - r.top;
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"motion test", WS_POPUP | WS_VISIBLE,
                                r.left, r.top, w, h, nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return;
    HDC dc = GetDC(hwnd);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, w, h);
    SelectObject(mem, bmp);
    HFONT font = CreateFontW(-28, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    SelectObject(mem, font);
    SetBkMode(mem, TRANSPARENT);
    const wchar_t* words[] = {L"latency ", L"tablet ", L"display ", L"encoder ", L"frame ", L"pressure ", L"window ",
                              L"scroll ", L"pixel ", L"stream ", L"Quick brown fox 0123456789 ", L"jumps over "};
    const int lineH = 36;
    // Pre-render a page of text twice as tall as the screen, then scroll through it by blitting (cheap per frame).
    int pageH = (h * 2 / lineH) * lineH;
    HDC page = CreateCompatibleDC(dc);
    HBITMAP pageBmp = CreateCompatibleBitmap(dc, w, pageH);
    SelectObject(page, pageBmp);
    SelectObject(page, font);
    SetBkMode(page, TRANSPARENT);
    RECT pr{0, 0, w, pageH};
    FillRect(page, &pr, (HBRUSH)GetStockObject(WHITE_BRUSH));
    for (int y = 0, line = 0; y < pageH; y += lineH, line++) {
        wchar_t buf[512];
        int n = 0;
        for (int k = 0; k < 24 && n < 480; k++) n += swprintf(buf + n, 512 - n, L"%s", words[(line * 7 + k * 3) % 12]);
        SetTextColor(page, (line % 5 == 0) ? RGB(200, 30, 30) : RGB(20, 20, 20));
        TextOutW(page, 20, y, buf, n);
    }
    int64_t start = nowUs(), end = start + seconds * 1000000LL;
    int frame = 0;
    for (; running && nowUs() < end; frame++) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        int off = (frame * 6) % (pageH - h);
        BitBlt(mem, 0, 0, w, h, page, 0, off, SRCCOPY);
        // A moving block for checking smoothness by eye.
        RECT blk{(frame * 12) % w, h - 140, (frame * 12) % w + 120, h - 20};
        FillRect(mem, &blk, (HBRUSH)GetStockObject(BLACK_BRUSH));
        BitBlt(dc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
        DwmFlush();  // pace to the compositor (the monitor's refresh rate)
    }
    LOG("motion test: drew %d frames in %.1f s (%.1f fps)", frame, (nowUs() - start) / 1e6,
        frame / ((nowUs() - start) / 1e6));
    DeleteObject(font);
    DeleteDC(page);
    DeleteObject(pageBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(hwnd, dc);
    DestroyWindow(hwnd);
}

// ---- TD_INK_TEST=<seconds>: a minimal drawing app covering only the streamed monitor. It paints every pen
// contact immediately, so the host can time "pen injected -> frame with the ink presented".
// When a pen touches down it also paints a big block, and g_inkPaintUs records when: the first frame Windows
// presents after that is marked for the tablet, which times pen touchdown -> that frame on its screen.
std::atomic<int64_t> g_inkPaintUs{0};
LRESULT CALLBACK inkProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_POINTERDOWN || m == WM_POINTERUPDATE) {
        UINT32 id = GET_POINTERID_WPARAM(w);
        POINTER_INFO pi{};
        if (GetPointerInfo(id, &pi) && (pi.pointerFlags & POINTER_FLAG_INCONTACT)) {
            POINT pt = pi.ptPixelLocation;
            ScreenToClient(h, &pt);
            HDC dc = GetDC(h);
            SelectObject(dc, GetStockObject(BLACK_BRUSH));
            Ellipse(dc, pt.x - 4, pt.y - 4, pt.x + 4, pt.y + 4);
            if (m == WM_POINTERDOWN) {
                static bool dark = false;
                dark = !dark;
                RECT block{0, 0, 200, 200};
                FillRect(dc, &block, (HBRUSH)GetStockObject(dark ? BLACK_BRUSH : GRAY_BRUSH));
                GdiFlush();
                g_inkPaintUs = nowUs();
            }
            ReleaseDC(h, dc);
        }
        return 0;
    }
    if (m == WM_ERASEBKGND) {
        RECT r;
        GetClientRect(h, &r);
        FillRect((HDC)w, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
        return 1;
    }
    return DefWindowProcW(h, m, w, l);
}

void runInkTest(RECT r, int seconds, std::atomic<bool>& running) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = inkProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"TDInkTest";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"ink test", WS_POPUP | WS_VISIBLE,
                                r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance,
                                nullptr);
    if (!hwnd) return;
    int64_t end = nowUs() + seconds * 1000000LL, nextClear = nowUs() + 2000000;
    while (running && nowUs() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
        if (nowUs() > nextClear) {  // keep the canvas fresh so new dots always change pixels
            InvalidateRect(hwnd, nullptr, TRUE);
            nextClear = nowUs() + 2000000;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 2, QS_ALLINPUT);
    }
    DestroyWindow(hwnd);
}

void runSession(SOCKET sock, const Options& cliOpt, const char* transportName) {
    Connection conn(sock);

    uint8_t type;
    std::vector<uint8_t> payload;
    if (!conn.recvMsg(type, payload) || type != proto::C_HELLO || payload.size() < sizeof(proto::Hello)) {
        LOG("client did not send HELLO");
        return;
    }
    proto::Hello hello;
    std::memcpy(&hello, payload.data(), sizeof(hello));
    LOG("tablet connected: %ux%u @ %uHz (protocol v%u)", hello.screenW, hello.screenH, hello.refreshHz, hello.version);

    // Stream settings chosen in the tablet app (protocol v2+). Options given on the command line win.
    proto::HelloSettings hs{};
    if (payload.size() >= sizeof(proto::Hello) + sizeof(proto::HelloSettings))
        std::memcpy(&hs, payload.data() + sizeof(proto::Hello), sizeof(hs));
    Options opt = cliOpt;
    const bool knowsCaps = hello.version >= 2;
    const bool hevcOk = !knowsCaps || (hs.caps & proto::CAP_HEVC) != 0;
    if (!cliOpt.codecSet)
        opt.hevc = knowsCaps && hevcOk && (hs.codec == proto::CODEC_PREF_HEVC || hs.codec == proto::CODEC_PREF_AUTO);
    if (opt.hevc && !hevcOk) {
        LOG("the tablet can't decode HEVC: using H.264");
        opt.hevc = false;
    }
    if (!cliOpt.fps && hs.fps) opt.fps = (int)hs.fps;
    if (!cliOpt.bitrateSet && hs.bitrateKbps) opt.bitrateKbps = (int)hs.bitrateKbps;
    uint32_t monW = hello.screenW, monH = hello.screenH;
    if (hs.scalePct >= 25 && hs.scalePct < 100) {
        monW = (hello.screenW * hs.scalePct / 100) & ~7u;
        monH = (hello.screenH * hs.scalePct / 100) & ~1u;
    }
    // Optional device name after the settings (u16 length + UTF-8), e.g. "Galaxy Tab S8+".
    std::string deviceName = "tablet";
    size_t nameOff = sizeof(proto::Hello) + sizeof(proto::HelloSettings);
    if (payload.size() >= nameOff + 2) {
        uint16_t n;
        std::memcpy(&n, payload.data() + nameOff, 2);
        if (n && payload.size() >= nameOff + 2 + n) deviceName.assign((const char*)payload.data() + nameOff + 2, n);
    }
    if (knowsCaps)
        LOG("tablet settings: codec %s, %u Hz, %d kbps, resolution %ux%u (%u%%)", opt.hevc ? "HEVC" : "H.264",
            opt.fps ? (unsigned)opt.fps : hello.refreshHz, opt.bitrateKbps, monW, monH, hs.scalePct ? hs.scalePct : 100);

    // Plug in our virtual monitor at the tablet's native mode and wait for Windows to bring it up.
    VirtualMonitor vmon;
    auto outs = enumerateOutputs();
    int idx = -1;
    if (opt.display < 0 && opt.virtualMonitor && vmon.plug(monW, monH, opt.fps ? (unsigned)opt.fps : hello.refreshHz)) {
        for (int i = 0; i < 80 && idx < 0 && !g_quit; i++) {
            // Our monitor, by identity: Windows may run it at another resolution than we offered first (it
            // remembers what the user picked in Display settings), and that's fine: we stream what it shows.
            std::wstring gdi = VirtualMonitor::activeGdiName();
            if (!gdi.empty()) {
                outs = enumerateOutputs();
                for (size_t k = 0; k < outs.size(); k++)
                    if (gdi == outs[k].desc.DeviceName) idx = (int)k;
            }
            // Windows picks its own layout for a monitor set it hasn't seen before (often "Duplicate").
            // After 2 s, ask for "Extend" (same as Win+P -> Extend); Windows remembers it afterwards.
            if (idx < 0 && i == 20) {
                LONG r = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
                LOG("virtual monitor not in the desktop yet; switching Windows to 'Extend' (result %ld)", r);
            }
            if (idx < 0) Sleep(100);
        }
        if (idx < 0) {
            // Don't fall back to streaming another monitor: that shows the wrong screen on the device and hides
            // the problem. (The fallback below is only for PCs without the driver, or --display / --no-virtual.)
            LOG("the Tabula monitor didn't come up in Windows; unplugging it and retrying shortly");
            setStatus("The Tabula screen didn't appear in Windows (retrying; see log)");
            vmon.close();
            for (int i = 0; i < 50 && !g_quit && !g_restart; i++) Sleep(100);
            return;
        }
    }
    if (outs.empty()) {
        LOG("no monitors found");
        return;
    }
    if (idx < 0) idx = opt.display >= 0 ? opt.display : pickOutput(outs, hello);
    if (idx >= (int)outs.size()) idx = 0;
    const OutputInfo& out = outs[idx];
    const RECT& mr = out.desc.DesktopCoordinates;
    LOG("streaming monitor [%d] %ls (%ldx%ld @ %dHz)", idx, out.desc.DeviceName, mr.right - mr.left,
        mr.bottom - mr.top, out.hz);

    // ---- D3D11 device on the GPU that owns that monitor
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl;
    HRESULT hr = D3D11CreateDevice(out.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) {
        LOG("D3D11CreateDevice failed: 0x%08lX", hr);
        return;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(ctx.As(&mt))) mt->SetMultithreadProtected(TRUE);  // the encoder MFT uses it from its own threads

    DesktopCapture cap;
    if (!cap.init(dev.Get(), out.output.Get())) return;

    int encW = opt.encW ? opt.encW : cap.width();
    int encH = opt.encH ? opt.encH : cap.height();
    encW &= ~1;
    encH &= ~1;

    NV12Converter conv;
    if (!conv.init(dev.Get(), cap.width(), cap.height(), encW, encH)) return;

    EncoderConfig ec;
    ec.width = encW;
    ec.height = encH;
    ec.fps = opt.fps ? opt.fps : out.hz;
    ec.bitrateKbps = opt.bitrateKbps;
    ec.hevc = opt.hevc;
    ec.vbvFrames = opt.vbvFrames;
    std::unique_ptr<VideoEncoder> encPtr = createEncoder(dev.Get(), ec, opt.encoder);
    if (!encPtr) return;
    VideoEncoder& enc = *encPtr;
    LOG("encoding %dx%d %s @ %d fps, %d kbps with %s", encW, encH, ec.hevc ? "HEVC" : "H.264", ec.fps, ec.bitrateKbps,
        enc.name());
    {
        char st[256];
        std::snprintf(st, sizeof(st), "Connected: %s - %s, %s %dx%d @ %d Hz", deviceName.c_str(), transportName,
                      ec.hevc ? "HEVC" : "H.264", encW, encH, ec.fps);
        setStatus(st);
    }

    InputInjector inj;
    inj.init(mr, out.desc.DeviceName);

    uint32_t cfg[3] = {(uint32_t)encW, (uint32_t)encH, ec.hevc ? proto::CODEC_HEVC : proto::CODEC_H264};
    conn.send(proto::H_CONFIG, cfg, sizeof(cfg));

    std::atomic<bool> running{true};
    std::atomic<bool> keyRequest{true};
    std::atomic<uint32_t> penMsgs{0}, touchMsgs{0};
    // Pen timing. clockOffsetUs maps tablet time to ours (sent by the tablet). inkPendingUs is when the oldest
    // pen contact not yet seen in a captured frame was injected (only measured with TD_INK_TEST).
    std::atomic<int64_t> clockOffsetUs{0};
    std::atomic<bool> clockValid{false};
    std::atomic<int64_t> inkPendingUs{0};
    static const bool inkTest = std::getenv("TD_INK_TEST") != nullptr;
    std::mutex penStatMu;
    std::vector<double> penInMs, inkMs;
    // Ink test: tablet event time of the last pen touchdown whose ink hasn't been seen in a frame yet.
    std::atomic<uint64_t> tapEventNs{0};
    std::atomic<int64_t> lastPenUs{0};  // last pen message of any kind (hover too)

    // ---- receive thread: input injection, keyframe requests, ping
    static const bool debugInput = std::getenv("TD_DEBUG") != nullptr;
    std::thread reader([&] {
        uint8_t t;
        std::vector<uint8_t> p;
        while (running && conn.recvMsg(t, p)) {
            switch (t) {
                case proto::C_PEN:
                    for (size_t off = 0; off + sizeof(proto::PenMsg) <= p.size(); off += sizeof(proto::PenMsg)) {
                        proto::PenMsg m;
                        std::memcpy(&m, p.data() + off, sizeof(m));
                        if (debugInput)
                            LOG("pen a=%u b=%u %.3f,%.3f p=%.2f tilt %.0f,%.0f", m.action, m.buttons, m.x, m.y,
                                m.pressure, m.tiltX, m.tiltY);
                        inj.pen(m);
                        penMsgs++;
                        lastPenUs = nowUs();
                        if (m.action == 1 || m.action == 2) {  // contact: down / move
                            int64_t now = nowUs();
                            if (clockValid) {
                                std::lock_guard<std::mutex> lk(penStatMu);
                                penInMs.push_back((now - ((int64_t)(m.timeNs / 1000) + clockOffsetUs.load())) / 1000.0);
                            }
                            int64_t zero = 0;
                            if (inkTest) inkPendingUs.compare_exchange_strong(zero, now);
                            if (inkTest && m.action == 1) {
                                g_inkPaintUs = 0;
                                tapEventNs = m.timeNs;
                            }
                        }
                    }
                    break;
                case proto::C_TOUCH:
                    if (!p.empty()) {
                        size_t n = std::min<size_t>(p[0], (p.size() - 1) / sizeof(proto::TouchPt));
                        std::vector<proto::TouchPt> pts(n);
                        if (n) std::memcpy(pts.data(), p.data() + 1, n * sizeof(proto::TouchPt));
                        inj.touch(pts.data(), n);
                        touchMsgs++;
                    }
                    break;
                case proto::C_KEYFRAME:
                    keyRequest = true;
                    break;
                case proto::C_PING: {
                    // Echo the tablet's timestamp and add ours, so the tablet can map its clock to the host's.
                    std::vector<uint8_t> r(p.begin(), p.begin() + std::min<size_t>(p.size(), 8));
                    r.resize(8);
                    int64_t hostUs = nowUs();
                    r.insert(r.end(), (uint8_t*)&hostUs, (uint8_t*)&hostUs + 8);
                    conn.send(proto::H_PONG, r.data(), (uint32_t)r.size());
                    break;
                }
                case proto::C_CLOCK:
                    if (p.size() >= 8) {
                        int64_t off;
                        std::memcpy(&off, p.data(), 8);
                        clockOffsetUs = off;
                        clockValid = true;
                    }
                    break;
                case proto::C_STATS: {
                    static int64_t lastTabletLog = 0;
                    if (g_verboseStats || nowUs() - lastTabletLog > 30000000) {
                        LOG("  tablet: %.*s", (int)p.size(), (const char*)p.data());
                        lastTabletLog = nowUs();
                    }
                    break;
                }
                default:
                    break;
            }
        }
        inj.releaseAll();
        running = false;
    });

    std::thread motion;
    if (const char* it = std::getenv("TD_INK_TEST")) {
        RECT r = mr;
        int secs = std::max(1, atoi(it));
        motion = std::thread([r, secs, &running] { runInkTest(r, secs, running); });
    } else if (const char* mt = std::getenv("TD_MOTION_TEST")) {
        RECT r = mr;
        int secs = std::max(1, atoi(mt));
        motion = std::thread([r, secs, &running] { runMotionTest(r, secs, running); });
    }

    // ---- capture / encode loop
    uint64_t bytesOut = 0, framesOut = 0;
    int64_t statT = nowUs();
    // Timing: pts is the host clock (nowUs) at which Windows presented the frame. The encoder keeps frame
    // order (no B-frames), so a FIFO of submit times gives each output's encode time.
    std::deque<int64_t> submitted;
    struct Acc {
        double sum = 0, max = 0;
        int n = 0;
        void add(double v) { sum += v; n++; if (v > max) max = v; }
        double avg() const { return n ? sum / n : 0; }
    } encMs, capMs;
    std::map<int64_t, uint64_t> inkMarks;  // ink test: pts -> tablet event time of the touchdown it first shows
    uint64_t inkMarkNext = 0;              // touchdown seen in a captured frame, attached to the next encode
    auto onOutput = [&](const uint8_t* data, size_t size, bool key, int64_t ptsUs) {
        int64_t t = nowUs();
        if (!submitted.empty()) {
            encMs.add((t - submitted.front()) / 1000.0);
            submitted.pop_front();
        }
        capMs.add((t - ptsUs) / 1000.0);
#pragma pack(push, 1)
        struct { uint8_t flags; int64_t pts; uint64_t tapNs; } vh{(uint8_t)(key ? proto::VF_KEY : 0), ptsUs, 0};
#pragma pack(pop)
        size_t hdr = 9;
        auto mark = inkMarks.find(ptsUs);
        if (mark != inkMarks.end()) {  // ink test only: this frame first shows a pen touchdown
            vh.flags |= proto::VF_INK_MARK;
            vh.tapNs = mark->second;
            hdr = sizeof(vh);
            inkMarks.erase(mark);
        }
        if (!conn.send(proto::H_VIDEO, &vh, (uint32_t)hdr, data, (uint32_t)size)) running = false;
        bytesOut += size;
        framesOut++;
    };

    int64_t lastPts = 0;
    // Windows composes an indirect display as fast as its driver takes frames (200+ fps), so cap encoding
    // at the target rate. The capture texture always holds the newest image, so a capped frame is never stale.
    const int64_t periodUs = 1000000 / std::max(ec.fps, 1);
    int64_t lastEncodeUs = 0;
    bool lastWasKeepAlive = false;
    // Keep the video going this long after the last pen event (hover included, so it's running before a touch).
    constexpr int64_t kPenKeepAliveUs = 1000000;
    bool pending = false;
    ID3D11Texture2D* lastSurface = nullptr;
    int64_t lastImageUs = 0;
    int refines = 0;

    while (running && !g_quit && !g_restart) {
        // Block on the encoder only while it is busy; otherwise just collect finished output.
        if (!enc.pump(!enc.wantsInput(), onOutput)) break;
        if (!enc.wantsInput()) continue;

        bool image = false;
        CursorUpdate cu;
        UINT waitMs = 16;
        static const bool noKeepAlive = std::getenv("TD_NO_KEEPALIVE") != nullptr;  // for A/B measurements
        const bool penActive = !noKeepAlive && nowUs() - lastPenUs.load() < kPenKeepAliveUs;
        if (pending || (penActive && lastSurface)) {
            int64_t due = lastEncodeUs + periodUs - nowUs();
            waitMs = due > 1000 ? (UINT)(due / 1000) : 0;
        }
        hr = cap.acquire(waitMs, image, cu);
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
            LOG("desktop duplication lost, re-creating");
            int w = cap.width(), h = cap.height();
            if (!cap.reinit() || cap.width() != w || cap.height() != h) {
                LOG("monitor mode changed; ending session so the tablet reconnects with the new size");
                break;
            }
            keyRequest = true;
            continue;
        }
        if (FAILED(hr) && hr != DXGI_ERROR_WAIT_TIMEOUT) {
            LOG("AcquireNextFrame failed: 0x%08lX", hr);
            break;
        }

        if (cu.shapeChanged) {
            std::vector<uint8_t> msg(16 + cu.argb.size() * 4);
            int32_t hdr[4] = {cu.w, cu.h, cu.hotX, cu.hotY};
            std::memcpy(msg.data(), hdr, 16);
            std::memcpy(msg.data() + 16, cu.argb.data(), cu.argb.size() * 4);
            conn.send(proto::H_CURSOR_SHAPE, msg.data(), (uint32_t)msg.size());
        }
        if (cu.posChanged) {
#pragma pack(push, 1)
            struct { int32_t x, y; uint8_t vis; } cp;
#pragma pack(pop)
            // Cursor position is in monitor pixels; convert to video pixels.
            cp.x = (int32_t)((int64_t)cu.x * encW / cap.width());
            cp.y = (int32_t)((int64_t)cu.y * encH / cap.height());
            cp.vis = cu.visible ? 1 : 0;
            conn.send(proto::H_CURSOR_POS, &cp, sizeof(cp));
        }

        const int64_t now = nowUs();
        if (image) pending = true;
        if (image && inkTest) {
            int64_t painted = g_inkPaintUs.load();
            if (painted && cap.lastPresentUs() > painted && tapEventNs.load()) {
                inkMarkNext = tapEventNs.exchange(0);
                g_inkPaintUs = 0;
            }
            int64_t since = inkPendingUs.load();
            if (since && cap.lastPresentUs() > since) {
                std::lock_guard<std::mutex> lk(penStatMu);
                inkMs.push_back((cap.lastPresentUs() - since) / 1000.0);
                inkPendingUs = 0;
            }
        }
        // After a keep-alive repeat a new image goes out at once instead of waiting a whole period behind it.
        if (pending && now - lastEncodeUs >= (lastWasKeepAlive ? 1500 : periodUs - 500)) {
            pending = false;
            lastEncodeUs = now;
            lastWasKeepAlive = false;
            ID3D11Texture2D* surf = enc.nextSurface();
            if (!conv.convert(cap.frame(), surf)) break;
            int64_t pts = std::max(cap.lastPresentUs() ? cap.lastPresentUs() : now, lastPts + 1);
            lastPts = pts;
            if (inkMarkNext) {
                inkMarks[pts] = inkMarkNext;
                inkMarkNext = 0;
            }
            submitted.push_back(nowUs());
            if (!enc.encode(surf, pts, keyRequest.exchange(false))) break;
            lastSurface = surf;
            lastImageUs = now;
            refines = 0;
        } else if (!pending && lastSurface && penActive && now - lastEncodeUs >= periodUs - 500) {
            // Pen in use, screen unchanged: repeat the last frame (a few hundred bytes) every refresh. With no new
            // video the tablet's compositor goes idle, and the next frame then takes ~15 ms instead of ~7 to show.
            int64_t pts = std::max(now, lastPts + 1);
            lastPts = pts;
            submitted.push_back(nowUs());
            if (!enc.encode(lastSurface, pts, keyRequest.exchange(false))) break;
            lastEncodeUs = now;
            lastWasKeepAlive = true;
        } else if (!pending && lastSurface && (keyRequest || (refines < 3 && now - lastImageUs > 100000LL * (refines + 1)))) {
            // Screen is static: re-encode the last frame a few times so CBR can sharpen it,
            // or answer a keyframe request.
            int64_t pts = std::max(now, lastPts + 1);
            lastPts = pts;
            submitted.push_back(nowUs());
            if (!enc.encode(lastSurface, pts, keyRequest.exchange(false))) break;
            refines++;
        }

        if (now - statT > 2000000) {
            double s = (now - statT) / 1e6;
            static int64_t lastHostLog = 0;
            if (g_verboseStats || now - lastHostLog > 30000000) {
            lastHostLog = now;
            LOG("  host: desktop %.1f fps, sent %.1f fps, %.1f Mbit/s, encode %.1f ms (max %.1f), present->sent %.1f ms (max %.1f), "
                "pen %u, touch %u",
                cap.takeDesktopFrames() / s, framesOut / s, bytesOut * 8 / s / 1e6, encMs.avg(), encMs.max, capMs.avg(), capMs.max,
                penMsgs.load(), touchMsgs.load());
            }
            penMsgs = 0;
            touchMsgs = 0;
            {
                std::lock_guard<std::mutex> lk(penStatMu);
                auto summary = [](std::vector<double>& v) {
                    if (v.empty()) return std::string("-");
                    std::sort(v.begin(), v.end());
                    double sum = 0;
                    for (double x : v) sum += x;
                    char b[64];
                    std::snprintf(b, sizeof(b), "%.1f/%.1f/%.1f", sum / v.size(), v[v.size() * 95 / 100], v.back());
                    v.clear();
                    return std::string(b);
                };
                if (!penInMs.empty() || !inkMs.empty())
                    LOG("  pen (avg/p95/max ms): tablet event -> host %s, injected -> ink presented %s",
                        summary(penInMs).c_str(), summary(inkMs).c_str());
            }
            framesOut = bytesOut = 0;
            encMs = {};
            capMs = {};
            statT = now;
        }
    }

    running = false;
    conn.shutdownSocket();
    reader.join();
    if (motion.joinable()) motion.join();
    LOG("session ended");
    setStatus("Waiting for a device...");
}

void runAdbSetup(bool launchApp) {
    char cmd[128];
    std::snprintf(cmd, sizeof(cmd), "adb reverse tcp:%u tcp:%u >nul 2>&1", proto::kPort, proto::kPort);
    runQuiet(cmd);
    if (launchApp) runQuiet("adb shell am start -n app.tabula/.MainActivity >nul 2>&1");
}

void usage() {
    LOG("usage: tabula [options]  (no options: tray app)\n"
        "  --list            list monitors and exit\n"
        "  --display N       stream monitor N from --list (default: auto)\n"
        "  --size WxH        encode resolution (default: monitor resolution)\n"
        "  --fps N           refresh rate of the virtual monitor and encoder, e.g. 60 to halve the load\n"
        "                    (default: the tablet's refresh rate)\n"
        "  --bitrate KBPS    target bitrate in kbit/s (default 40000)\n"
        "  --hevc / --h264   force the codec (default: the tablet app's setting)\n"
        "  --no-adb          don't run 'adb reverse' / launch the app\n"
        "  --encoder E       auto (default): NVENC directly if available, else Media Foundation;\n"
        "                    nvenc / mf to force one\n"
        "  --vbv N           max frame size in average frames' worth (default 3; 0 = encoder default)\n"
        "  --serial S        adb serial of the device to use (default: the only/first one)\n"
        "  --transport T     auto (default): direct USB network if the tablet is rooted, else adb tunnel;\n"
        "                    usb: direct USB network only; adb: adb tunnel only\n"
        "  --no-virtual      don't create the virtual monitor (stream an existing one)\n"
        "  --console         show the log in a console window\n"
        "  --no-tray         run without the tray icon (e.g. from a script)");
}


// ---- --pen-test: opens a window covering the chosen monitor, injects a pen stroke into it and logs
// the WM_POINTER messages Windows delivers (input only ever lands in our own window).
LRESULT CALLBACK penTestProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg >= WM_POINTERUPDATE && msg <= WM_POINTERLEAVE || msg == WM_POINTERENTER) {
        UINT32 id = GET_POINTERID_WPARAM(wp);
        POINTER_INPUT_TYPE t = PT_POINTER;
        GetPointerType(id, &t);
        POINTER_PEN_INFO pi{};
        if (t == PT_PEN && GetPointerPenInfo(id, &pi))
            LOG("  msg 0x%04x pen id %u at %ld,%ld pressure %u tilt %d,%d flags 0x%lx", msg, id,
                pi.pointerInfo.ptPixelLocation.x, pi.pointerInfo.ptPixelLocation.y, pi.pressure, pi.tiltX, pi.tiltY,
                (unsigned long)pi.pointerInfo.pointerFlags);
        else
            LOG("  msg 0x%04x pointer id %u type %d", msg, id, (int)t);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void pumpFor(int ms) {
    int64_t end = nowUs() + ms * 1000LL;
    while (nowUs() < end) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        Sleep(1);
    }
}

HWND createCatchAllWindow() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = penTestProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"td_pen_test";
    wc.hbrBackground = (HBRUSH)GetStockObject(GRAY_BRUSH);
    RegisterClassW(&wc);
    // Cover the whole virtual desktop so injected input can only ever land in this window.
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    HWND w = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"pen test", WS_POPUP | WS_VISIBLE, vx, vy, vw, vh,
                             nullptr, nullptr, wc.hInstance, nullptr);
    SetForegroundWindow(w);
    return w;
}

// --pen-monitor N: just log pointer messages for N seconds (run a real session alongside).
int runPenMonitor(int seconds) {
    HWND w = createCatchAllWindow();
    pumpFor(seconds * 1000);
    DestroyWindow(w);
    return 0;
}

int runPenTest(int display) {
    auto outs = enumerateOutputs();
    const RECT r = outs[display >= 0 && display < (int)outs.size() ? display : 0].desc.DesktopCoordinates;
    HWND w = createCatchAllWindow();
    pumpFor(300);

    InputInjector inj;
    if (!inj.init(r)) return 1;
    auto send = [&](uint8_t action, float x, float y, float p) {
        proto::PenMsg m{};
        m.action = action;
        m.x = x;
        m.y = y;
        m.pressure = p;
        m.tiltX = 20;
        m.tiltY = -10;
        LOG("inject action %d at %.2f,%.2f p=%.2f", action, x, y, p);
        inj.pen(m);
        pumpFor(40);
        POINT c;
        GetCursorPos(&c);
        LOG("    cursor now %ld,%ld", c.x, c.y);
    };
    send(proto::PEN_HOVER, 0.4f, 0.5f, 0);
    send(proto::PEN_HOVER, 0.45f, 0.5f, 0);
    send(proto::PEN_DOWN, 0.5f, 0.5f, 0.3f);
    send(proto::PEN_MOVE, 0.55f, 0.5f, 0.6f);
    send(proto::PEN_MOVE, 0.6f, 0.5f, 0.9f);
    send(proto::PEN_UP, 0.6f, 0.5f, 0);
    send(proto::PEN_HOVER, 0.62f, 0.5f, 0);
    send(proto::PEN_LEAVE, 0.62f, 0.5f, 0);
    pumpFor(200);
    DestroyWindow(w);
    return 0;
}

}  // namespace

std::atomic<bool> g_serviceDone{false};


// Newly connected device: install/update the app, wake the screen (the app only listens while it's visible)
// and bring the app to the front. Done once per connection, so a screen the user turns off stays off.
void startAppOnDevice() {
    ensureAppOnDevice(g_reinstallApp.exchange(false));
    runQuiet("adb shell input keyevent KEYCODE_WAKEUP >nul 2>&1");
    runQuiet("adb shell wm dismiss-keyguard >nul 2>&1");  // works when there's no PIN/pattern
    runQuiet("adb shell am start -n app.tabula/.MainActivity >nul 2>&1");
}

// True when the Tabula app has a running process on the device (foreground or background).
bool appIsRunning() {
    std::string out;
    runQuiet("adb shell pidof app.tabula 2>nul", &out);
    return out.find_first_of("0123456789") != std::string::npos;
}

// True when adb sees a device (so installing the app makes sense).
bool runCaptureState() {
    std::string out;
    runQuiet("adb get-state 2>nul", &out);
    return out.find("device") != std::string::npos;
}

// Serials of the devices adb can talk to right now.
std::vector<std::string> adbSerials() {
    std::vector<std::string> serials;
    std::string list;
    runQuiet("adb devices 2>nul", &list);
    size_t pos = 0;
    while (pos < list.size()) {
        size_t eol = list.find('\n', pos);
        std::string line = list.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? list.size() : eol + 1;
        char sr[128], state[64];
        if (std::sscanf(line.c_str(), "%127s %63s", sr, state) == 2 && std::strcmp(state, "device") == 0)
            serials.push_back(sr);
    }
    return serials;
}

// The streaming service: finds the device, connects (USB network or adb tunnel) and runs sessions until quit.
void serviceLoop(Options opt, SOCKET ls) {
    const Options cli = opt;
    // "First connected device" (no serial chosen in the tray): the device picked automatically. It stays pinned
    // while it's attached, so plugging in a second device doesn't leave adb unsure which one is meant
    // ("more than one device") or steal the session from the first.
    bool autoPick = false;
    std::string autoSerial;
    int64_t missingSince = 0;
    // PC settings from the tray (settings.ini); options given on the command line win.
    auto applySettings = [&]() {
        PcSettings ps = PcSettings::load();
        if (!cli.encoderSet) opt.encoder = ps.encoder;
        if (!cli.transportSet)
            opt.transport = ps.transport == PcSettings::Transport::Usb   ? Options::Transport::Usb
                            : ps.transport == PcSettings::Transport::Adb ? Options::Transport::Adb
                                                                         : Options::Transport::Auto;
        autoPick = !cli.serialSet && ps.serial.empty() && opt.adb;
        autoSerial.clear();
        missingSince = 0;
        if (!cli.serialSet) _putenv_s("ANDROID_SERIAL", ps.serial.c_str());  // empty = unset
    };
    // Returns true when the automatically picked device changed (the caller then starts over with it).
    auto pickDevice = [&]() -> bool {
        if (!autoPick) return false;
        auto serials = adbSerials();
        for (const auto& s : serials)
            if (s == autoSerial) {
                missingSince = 0;
                return false;  // still attached: keep it
            }
        // Gone for a moment (switching a rooted tablet to USB networking drops adb for a few seconds, and so does
        // a replug): give it a while before moving on to another device.
        if (!autoSerial.empty()) {
            if (!missingSince) missingSince = nowUs();
            if (nowUs() - missingSince < 15000000) return false;
        }
        missingSince = 0;
        std::string next = serials.empty() ? std::string() : serials[0];
        if (next == autoSerial) return false;
        if (!next.empty())
            LOG(serials.size() > 1 ? "%zu devices attached; using %s (pick another in the Device menu)"
                                   : "%zu device attached: %s",
                serials.size(), next.c_str());
        autoSerial = next;
        // Even with one device it's named explicitly, so a second one plugged in later can't confuse adb.
        _putenv_s("ANDROID_SERIAL", autoSerial.c_str());
        return true;
    };
    applySettings();
    pickDevice();
    setStatus("Waiting for a device...");

    auto tune = [](SOCKET s) {
        SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
        int nd = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&nd, sizeof(nd));
        int sb = 4 << 20;
        setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char*)&sb, sizeof(sb));
    };

    // Direct USB networking needs adb (for setup) and root on the tablet; without them use the adb tunnel.
    bool tryUsb = opt.adb && opt.transport != Options::Transport::Adb;
    bool appLaunched = false;
    bool reverseActive = false;
    int64_t lastAdb = 0;
    int noRootStrikes = 0;     // a single failed root check can be an adb hiccup: only believe it after 3 in a row
    int64_t usbRetryAt = 0;    // after giving up on the USB network (auto mode), try it again from this time
    // The app is opened once per connection, but if it isn't running at all (updated, crashed, killed) it is opened
    // again; an app the user only sent to the background is left alone.
    auto ensureAppRunning = [&]() {
        if (appLaunched && appIsRunning()) return;
        if (appLaunched) LOG("the Tabula app isn't running on the device: starting it");
        startAppOnDevice();
        appLaunched = true;
    };
    while (!g_quit) {
        if (!tryUsb && usbRetryAt && nowUs() > usbRetryAt && opt.adb && opt.transport == Options::Transport::Auto) {
            tryUsb = true;  // give the USB network another chance (a hiccup may have made it look unavailable)
            usbRetryAt = 0;
        }
        if (g_restart.exchange(false)) {
            applySettings();
            tryUsb = opt.adb && opt.transport != Options::Transport::Adb;
            appLaunched = false;
            if (reverseActive) runQuiet("adb reverse --remove-all >nul 2>&1");
            reverseActive = false;
            noRootStrikes = 0;
            usbRetryAt = 0;
            LOG("settings changed: restarting");
        }
        if (pickDevice()) {
            // A different device than before (or the first one appearing): set it up from scratch.
            tryUsb = opt.adb && opt.transport != Options::Transport::Adb;
            appLaunched = false;
            reverseActive = false;
            noRootStrikes = 0;
            usbRetryAt = 0;
        }
        if (tryUsb) {
            UsbLink link = setupUsbLink();
            if (link.result == UsbLink::Ok) {
                noRootStrikes = 0;
                if (reverseActive) {  // keep the app from also connecting through the tunnel
                    runQuiet("adb reverse --remove-all >nul 2>&1");
                    reverseActive = false;
                }
                ensureAppRunning();
                LOG("waiting for the tablet app on [%s%%%u]:%u (USB network) ...", link.tabletAddr.c_str(),
                    link.ifIndex, kDirectPort);
                SOCKET s = INVALID_SOCKET;
                for (int i = 0; i < 10 && s == INVALID_SOCKET && !g_quit && !g_restart; i++) {
                    s = connectUsbLink(link, 1000);
                    if (s == INVALID_SOCKET) Sleep(1000);
                }
                if (s != INVALID_SOCKET) {
                    LOG("connected over the USB network");
                    tune(s);
                    runSession(s, opt, "USB network");
                    continue;
                }
                if (!appIsRunning()) {
                    // Not a USB network problem: the app is gone (e.g. it was just updated). Start it and try again
                    // here, instead of falling back to the slower adb tunnel and staying there.
                    LOG("the Tabula app isn't running on the device: starting it");
                    startAppOnDevice();
                    continue;
                }
                LOG("tablet app not reachable over the USB network");
            } else if (link.result == UsbLink::NoDevice) {
                appLaunched = false;  // unplugged: start the app again when a device shows up
            } else if (link.result == UsbLink::NoRoot) {
                if (opt.transport == Options::Transport::Usb) {
                    LOG("--transport usb needs root on the tablet");
                    setStatus("USB network needs a rooted device (Connection menu)");
                    Sleep(3000);
                    continue;
                }
                if (++noRootStrikes < 3) {
                    LOG("root check failed (%d of 3); trying the USB network again", noRootStrikes);
                    Sleep(1000);
                    continue;
                }
                LOG("tablet is not rooted: using the adb tunnel (the USB network is tried again in a minute)");
                tryUsb = false;
                usbRetryAt = nowUs() + 60000000;
            } else if (link.result == UsbLink::Failed) {
                LOG("USB network setup failed%s",
                    opt.transport == Options::Transport::Usb ? "; retrying" : ": using the adb tunnel for now");
            }
            if (opt.transport == Options::Transport::Usb) {
                Sleep(2000);
                continue;
            }
        }

        // adb tunnel: the app connects to 127.0.0.1:47800 on the tablet and adb forwards it to us.
        // Re-applied now and then: the reverse is lost whenever the USB cable is replugged.
        if (opt.adb && (!reverseActive || nowUs() - lastAdb > 3000000)) {
            if (!reverseActive) LOG("waiting for the tablet on port %u (adb tunnel) ...", proto::kPort);
            bool online = opt.adb && runCaptureState();
            if (!online) appLaunched = false;  // unplugged: start the app again when a device shows up
            runAdbSetup(false);
            if (online) ensureAppRunning();
            reverseActive = true;
            lastAdb = nowUs();
        }
        // Wait a few seconds for the app; in auto mode then give the USB network another chance.
        int64_t until = nowUs() + (tryUsb ? 5000000 : 3000000);
        while (nowUs() < until && !g_quit && !g_restart) {
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(ls, &fds);
            timeval tv{0, 250000};
            if (select(0, &fds, nullptr, nullptr, &tv) <= 0) continue;
            SOCKET s = accept(ls, nullptr, nullptr);
            if (s == INVALID_SOCKET) continue;
            LOG("connected over the adb tunnel");
            tune(s);
            runSession(s, opt, "adb tunnel");
            lastAdb = 0;
            break;
        }
    }
    g_serviceDone = true;
}

// A GUI-subsystem app has no console. Started from a terminal, log to it; --console opens one.
void attachConsole(bool create) {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN) return;  // already redirected
    if (AttachConsole(ATTACH_PARENT_PROCESS) || (create && AllocConsole())) {
        freopen("CONOUT$", "w", stderr);
        freopen("CONOUT$", "w", stdout);
    }
}

int main(int argc, char** argv) {
    bool wantConsole = false;
    for (int i = 1; i < argc; i++) wantConsole |= std::strcmp(argv[i], "--console") == 0;
    attachConsole(wantConsole);
    {
        std::wstring dir = exeDir();
        if (GetFileAttributesW((dir + L"\\adb.exe").c_str()) != INVALID_FILE_ATTRIBUTES) {
            const wchar_t* path = _wgetenv(L"PATH");
            _wputenv_s(L"PATH", (dir + L";" + (path ? path : L"")).c_str());
        }
    }
    LOG("Tabula " TABULA_VERSION);
    g_verboseStats = wantConsole || std::getenv("TD_STATS") != nullptr;
    Options opt;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--list") opt.list = true;
        else if (a == "--display") opt.display = std::atoi(next());
        else if (a == "--size") std::sscanf(next(), "%dx%d", &opt.encW, &opt.encH);
        else if (a == "--fps") opt.fps = std::atoi(next());
        else if (a == "--bitrate") opt.bitrateKbps = std::atoi(next()), opt.bitrateSet = true;
        else if (a == "--hevc") opt.hevc = opt.codecSet = true;
        else if (a == "--h264") opt.hevc = false, opt.codecSet = true;
        else if (a == "--no-adb") opt.adb = false;
        else if (a == "--no-virtual") opt.virtualMonitor = false;
        else if (a == "--serial") _putenv_s("ANDROID_SERIAL", next()), opt.serialSet = true;
        else if (a == "--console") opt.console = true;
        else if (a == "--no-tray") opt.noTray = true;
        else if (a == "--encoder") {
            std::string e = next();
            opt.encoder = e == "nvenc" ? EncoderBackend::NvEnc
                          : e == "mf"  ? EncoderBackend::MediaFoundation
                                       : EncoderBackend::Auto;
            opt.encoderSet = true;
        }
        else if (a == "--vbv") opt.vbvFrames = std::atoi(next());
        else if (a == "--transport") {
            std::string t = next();
            if (t == "usb") opt.transport = Options::Transport::Usb;
            else if (t == "adb") opt.transport = Options::Transport::Adb;
            else opt.transport = Options::Transport::Auto;
            opt.transportSet = true;
        }
        else if (a == "--pen-test") opt.penTest = true;
        else if (a == "--pen-monitor") opt.penMonitor = std::atoi(next());
        else {
            usage();
            return a == "--help" || a == "-h" ? 0 : 1;
        }
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    LOG("monitors:");
    printOutputs(enumerateOutputs());
    if (opt.list) return 0;
    if (opt.penTest) return runPenTest(opt.display);
    if (opt.penMonitor) return runPenMonitor(opt.penMonitor);

    // One instance at a time (e.g. "Start with Windows" plus a manual start).
    CreateMutexW(nullptr, FALSE, L"Local\\Tabula.Host");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        LOG("Tabula is already running");
        if (!opt.noTray)
            MessageBoxW(nullptr, L"Tabula is already running. Look for its icon in the taskbar's tray area.", L"Tabula",
                        MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    timeBeginPeriod(1);

    // Not inheritable: child processes (adb, whose server lives on) must not keep our sockets open, or the
    // port stays taken after Tabula exits.
    SOCKET ls = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                           WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    BOOL yes = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(proto::kPort);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (sockaddr*)&addr, sizeof(addr)) != 0 || listen(ls, 1) != 0) {
        LOG("cannot listen on 127.0.0.1:%u (already running?)", proto::kPort);
        return 1;
    }

    if (opt.noTray) {
        serviceLoop(opt, ls);
        return 0;
    }
    std::thread service([opt, ls] { serviceLoop(opt, ls); });
    runTray();  // until Quit
    g_quit = true;
    // Give the service a moment to end the session cleanly (unplugs the virtual monitor); exiting also does.
    for (int i = 0; i < 40 && !g_serviceDone; i++) Sleep(100);
    if (g_serviceDone) service.join(); else service.detach();
    return 0;
}
