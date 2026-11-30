// Tabula virtual monitor: an Indirect Display (IddCx) user-mode driver.
//
// It creates one virtual monitor on demand. The host (tabletdisplay.exe) opens the device interface,
// sends IOCTL_TD_PLUG with the tablet's resolution/refresh rate, and Windows gets a new monitor it can
// extend the desktop onto. The host captures that monitor with Desktop Duplication as usual.
// When the host closes its handle (or dies), the monitor is unplugged again.
//
// The driver itself only has to keep the OS swap chain flowing: it acquires and releases every frame.

#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <avrt.h>
#include <dxgi1_5.h>
#include <d3d11_2.h>
#include <wrl/client.h>

#include <initguid.h>
#include "TabletDisplayShared.h"

#include <cstdarg>
#include <cstdio>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// Fixed container id so Windows remembers the monitor's settings (position, scaling) between plugs.
// {B7C2B5B4-4F0E-4E0B-9A63-6A0C8E1F3D21}
const GUID kMonitorContainerId = {0xb7c2b5b4, 0x4f0e, 0x4e0b, {0x9a, 0x63, 0x6a, 0x0c, 0x8e, 0x1f, 0x3d, 0x21}};

struct Mode {
    UINT w, h, hz;
};

// ----------------------------------------------------------------------------- in-memory log
// Read by the host with IOCTL_TD_GETLOG (a UMDF driver has no easy place to write files).

std::mutex g_logMu;
std::string g_log;

void tdlog(const char* fmt, ...) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "[%llu] ", (unsigned long long)GetTickCount64());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_logMu);
    g_log += buf;
    g_log += "\n";
    if (g_log.size() > 48 * 1024) g_log.erase(0, g_log.size() - 32 * 1024);
}

// ----------------------------------------------------------------------------- EDID
// A minimal EDID 1.4 block so Windows treats this like a normal monitor (name, stable identity so it
// remembers position/scaling). The mode list itself comes from modeList(), not from this EDID.

std::vector<BYTE> makeEdid() {
    std::vector<BYTE> e(128, 0);
    const BYTE header[] = {0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    memcpy(&e[0], header, 8);
    e[8] = 0x50;  e[9] = 0x90;   // manufacturer "TDP"
    e[10] = 0x01; e[11] = 0x00;  // product code
    e[12] = 0x01;                // serial number
    e[16] = 48;   e[17] = 36;    // week 48, 2026
    e[18] = 1;    e[19] = 4;     // EDID 1.4
    e[20] = 0xA5;                // digital, 8 bits per color, DisplayPort
    e[21] = 28;   e[22] = 17;    // 28 x 17 cm
    e[23] = 120;                 // gamma 2.2
    e[24] = 0x06;                // RGB, sRGB default, preferred timing is native
    const BYTE chroma[] = {0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54};  // sRGB
    memcpy(&e[25], chroma, 10);
    for (int i = 38; i < 54; i++) e[i] = 0x01;  // no standard timings
    // Detailed timing 1: 1920x1080 @ 60 (CEA timing; Windows uses our mode list anyway).
    const BYTE dtd[] = {0x02, 0x3A, 0x80, 0x18, 0x71, 0x38, 0x2D, 0x40, 0x58, 0x2C,
                        0x45, 0x00, 0x18, 0x11, 0x00, 0x00, 0x00, 0x1E};
    memcpy(&e[54], dtd, 18);
    // Display name (13 characters max).
    const BYTE nameHdr[] = {0x00, 0x00, 0x00, 0xFC, 0x00};
    memcpy(&e[72], nameHdr, 5);
    const char name[] = "Tabula";  // shown as the monitor's name in Windows' display settings
    const int len = (int)sizeof(name) - 1;
    for (int i = 0; i < 13; i++) e[77 + i] = i < len ? (BYTE)name[i] : i == len ? 0x0A : 0x20;  // EDID padding
    // Range limits: 24-240 Hz vertical, 1-255 kHz horizontal, 2550 MHz max pixel clock.
    const BYTE range[] = {0x00, 0x00, 0x00, 0xFD, 0x00, 24, 240, 1, 255, 255, 0x00, 0x0A,
                          0x20, 0x20, 0x20, 0x20, 0x20, 0x20};
    memcpy(&e[90], range, 18);
    e[111] = 0x10;  // dummy descriptor
    BYTE sum = 0;
    for (int i = 0; i < 127; i++) sum += e[i];
    e[127] = (BYTE)(256 - sum);
    return e;
}

// Refresh rate of the committed mode (set in EvtAdapterCommitModes); the swap chain is paced to it.
std::atomic<UINT> g_activeHz{0};

// ----------------------------------------------------------------------------- swap chain consumer

class SwapChainProcessor {
public:
    SwapChainProcessor(IDDCX_MONITOR monitor, IDDCX_SWAPCHAIN swapChain, LUID renderAdapter, HANDLE newFrameEvent)
        : monitor_(monitor), swapChain_(swapChain), renderAdapter_(renderAdapter), newFrame_(newFrameEvent) {
        terminate_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        cursorEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        thread_ = std::thread([this] { run(); });
    }

    ~SwapChainProcessor() {
        SetEvent(terminate_);
        if (thread_.joinable()) thread_.join();
        CloseHandle(terminate_);
        CloseHandle(cursorEvent_);
    }

private:
    void run() {
        DWORD taskIndex = 0;
        HANDLE avTask = AvSetMmThreadCharacteristicsW(L"Distribution", &taskIndex);
        runCore();
        // Deleting the swap chain tells the OS we are done with it; it will assign a new one if needed.
        WdfObjectDelete((WDFOBJECT)swapChain_);
        if (avTask) AvRevertMmThreadCharacteristics(avTask);
    }

    void runCore() {
        ComPtr<IDXGIFactory5> factory;
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> ctx;
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(renderAdapter_, IID_PPV_ARGS(&adapter));
        if (SUCCEEDED(hr))
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &ctx);
        ComPtr<IDXGIDevice> dxgiDevice;
        if (SUCCEEDED(hr)) hr = device.As(&dxgiDevice);
        if (FAILED(hr)) {
            tdlog("swapchain: D3D device on render adapter failed 0x%08lX", hr);
            return;
        }
        IDARG_IN_SWAPCHAINSETDEVICE setDevice{};
        setDevice.pDevice = dxgiDevice.Get();
        hr = IddCxSwapChainSetDevice(swapChain_, &setDevice);
        if (FAILED(hr)) {
            tdlog("swapchain: IddCxSwapChainSetDevice failed 0x%08lX", hr);
            return;
        }
        setupHardwareCursor();
        tdlog("swapchain: running (paced to %u Hz)", g_activeHz.load());
        UINT64 frames = 0;
        LARGE_INTEGER qpcFreq;
        QueryPerformanceFrequency(&qpcFreq);
        LONGLONG nextTick = 0;
        HANDLE paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                  TIMER_ALL_ACCESS);
        struct TimerGuard { HANDLE h; ~TimerGuard() { if (h) CloseHandle(h); } } timerGuard{paceTimer};

        HANDLE waits[] = {newFrame_, terminate_, cursorEvent_};
        for (;;) {
            IDARG_OUT_RELEASEANDACQUIREBUFFER buf{};
            hr = IddCxSwapChainReleaseAndAcquireBuffer(swapChain_, &buf);
            if (hr == E_PENDING) {
                DWORD r = WaitForMultipleObjects(3, waits, FALSE, 16);
                if (r == WAIT_OBJECT_0 + 1) return;  // terminate
                if (r == WAIT_OBJECT_0 + 2) drainCursor();
                continue;
            }
            if (FAILED(hr)) {  // swap chain abandoned (mode change, monitor gone, ...)
                tdlog("swapchain: ended 0x%08lX after %llu frames", hr, (unsigned long long)frames);
                return;
            }
            frames++;

            // We don't touch the image: the host captures this monitor via Desktop Duplication.
            ComPtr<IDXGIResource> surface;
            surface.Attach(buf.MetaData.pSurface);
            surface.Reset();

            if (FAILED(IddCxSwapChainFinishedProcessingFrame(swapChain_))) return;
            if (WaitForSingleObject(terminate_, 0) == WAIT_OBJECT_0) return;
            if (WaitForSingleObject(cursorEvent_, 0) == WAIT_OBJECT_0) drainCursor();

            // Pace to the monitor's refresh rate. Windows composes an indirect display as fast as the driver
            // takes frames (200+ fps here), which only wastes GPU time: the host can't send more than the
            // tablet shows. Holding the next acquire until the next refresh tick paces the compositor.
            UINT hz = g_activeHz.load();
            if (hz && paceTimer) {
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                LONGLONG period = qpcFreq.QuadPart / hz;
                if (nextTick == 0 || now.QuadPart - nextTick > period) nextTick = now.QuadPart;  // (re)sync
                nextTick += period;
                LONGLONG waitQpc = nextTick - now.QuadPart;
                if (waitQpc > 0) {
                    LARGE_INTEGER due;
                    due.QuadPart = -(waitQpc * 10000000 / qpcFreq.QuadPart);  // relative, 100 ns units
                    SetWaitableTimerEx(paceTimer, &due, 0, nullptr, nullptr, nullptr, 0);
                    HANDLE w2[] = {paceTimer, terminate_, cursorEvent_};
                    for (;;) {
                        DWORD r = WaitForMultipleObjects(3, w2, FALSE, INFINITE);
                        if (r == WAIT_OBJECT_0 + 1) return;
                        if (r == WAIT_OBJECT_0 + 2) {
                            drainCursor();
                            continue;
                        }
                        break;  // timer
                    }
                }
            }
        }
    }

    // Hardware cursor: Windows then leaves the cursor out of the frames (the host gets its shape and position
    // from Desktop Duplication and the tablet draws it as an overlay, with much lower latency than video).
    // We only have to acknowledge cursor updates; the data itself isn't used here.
    void setupHardwareCursor() {
        IDARG_IN_SETUP_HWCURSOR in{};
        in.CursorInfo.Size = sizeof(in.CursorInfo);
        in.CursorInfo.ColorXorCursorSupport = IDDCX_XOR_CURSOR_SUPPORT_EMULATION;
        in.CursorInfo.AlphaCursorSupport = TRUE;
        in.CursorInfo.MaxX = kCursorMax;
        in.CursorInfo.MaxY = kCursorMax;
        in.hNewCursorDataAvailable = cursorEvent_;
        NTSTATUS st = IddCxMonitorSetupHardwareCursor(monitor_, &in);
        tdlog("hardware cursor setup 0x%08lX", st);
        if (NT_SUCCESS(st)) cursorBuf_.resize(kCursorMax * kCursorMax * 4);
    }

    void drainCursor() {
        if (cursorBuf_.empty()) return;
        IDARG_IN_QUERY_HWCURSOR in{};
        in.LastShapeId = lastShapeId_;
        in.ShapeBufferSizeInBytes = (UINT)cursorBuf_.size();
        in.pShapeBuffer = cursorBuf_.data();
        IDARG_OUT_QUERY_HWCURSOR out{};
        if (NT_SUCCESS(IddCxMonitorQueryHardwareCursor(monitor_, &in, &out)) && out.IsCursorShapeUpdated)
            lastShapeId_ = out.CursorShapeInfo.ShapeId;
    }

    static constexpr UINT kCursorMax = 256;
    IDDCX_MONITOR monitor_;
    HANDLE cursorEvent_ = nullptr;
    std::vector<BYTE> cursorBuf_;
    DWORD lastShapeId_ = 0;
    IDDCX_SWAPCHAIN swapChain_;
    LUID renderAdapter_;
    HANDLE newFrame_;
    HANDLE terminate_ = nullptr;
    std::thread thread_;
};

// ----------------------------------------------------------------------------- driver state

// One device, one adapter, at most one monitor: a single global state object keeps this simple.
struct State {
    std::mutex opMu;
    std::mutex mu;
    WDFDEVICE device = nullptr;
    IDDCX_ADAPTER adapter = nullptr;
    bool adapterReady = false;
    IDDCX_MONITOR monitor = nullptr;
    std::unique_ptr<SwapChainProcessor> processor;
    bool wantPlugged = false;
    WDFFILEOBJECT owner = nullptr;  // handle that plugged the monitor
    Mode mode{2800, 1752, 120};
    Mode plugged{};
};
State g;

std::vector<Mode> modeList(const Mode& m) {
    std::vector<Mode> v;
    auto add = [&](UINT w, UINT h, UINT hz) {
        if (w < 640 || h < 480) return;
        for (auto& e : v)
            if (e.w == w && e.h == h && e.hz == hz) return;
        v.push_back({w, h, hz});
    };
    add(m.w, m.h, m.hz);  // preferred: the tablet's native mode
    if (m.hz != 60) add(m.w, m.h, 60);
    // Lower resolutions with the same aspect ratio (cheaper to encode, larger UI).
    const UINT scales[][2] = {{3, 4}, {2, 3}, {1, 2}};
    for (auto& s : scales) {
        UINT w = (m.w * s[0] / s[1]) & ~7u, h = (m.h * s[0] / s[1]) & ~1u;
        add(w, h, m.hz);
        if (m.hz != 60) add(w, h, 60);
    }
    return v;
}

DISPLAYCONFIG_VIDEO_SIGNAL_INFO signalInfo(const Mode& m, bool monitorMode) {
    DISPLAYCONFIG_VIDEO_SIGNAL_INFO s{};
    s.totalSize.cx = s.activeSize.cx = m.w;
    s.totalSize.cy = s.activeSize.cy = m.h;
    s.AdditionalSignalInfo.vSyncFreqDivider = monitorMode ? 0 : 1;
    s.AdditionalSignalInfo.videoStandard = 255;
    s.vSyncFreq.Numerator = m.hz;
    s.vSyncFreq.Denominator = 1;
    s.hSyncFreq.Numerator = m.hz * m.h;
    s.hSyncFreq.Denominator = 1;
    s.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
    s.pixelRate = (UINT64)m.hz * m.w * m.h;
    return s;
}

// Plug/unplug are serialized by g.opMu. g.mu only guards the fields and is never held while calling
// into IddCx, because IddCx may call our monitor callbacks (which take g.mu) from inside those calls.
void doUnplug() {
    IDDCX_MONITOR mon;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        mon = g.monitor;
        g.monitor = nullptr;
    }
    if (mon) tdlog("unplug: IddCxMonitorDeparture 0x%08lX", IddCxMonitorDeparture(mon));
}

NTSTATUS doPlug() {
    Mode want, plugged;
    bool ready, want_plugged;
    IDDCX_ADAPTER adapter;
    IDDCX_MONITOR cur;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        want = g.mode;
        plugged = g.plugged;
        ready = g.adapterReady;
        want_plugged = g.wantPlugged;
        adapter = g.adapter;
        cur = g.monitor;
    }
    if (!ready || !want_plugged) return STATUS_SUCCESS;  // AdapterInitFinished plugs later
    if (cur) {
        if (plugged.w == want.w && plugged.h == want.h && plugged.hz == want.hz) return STATUS_SUCCESS;
        doUnplug();
    }

    IDDCX_MONITOR_INFO mi{};
    mi.Size = sizeof(mi);
    mi.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED;
    mi.ConnectorIndex = 0;
    mi.MonitorDescription.Size = sizeof(mi.MonitorDescription);
    mi.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    static std::vector<BYTE> edid = makeEdid();
    mi.MonitorDescription.DataSize = (UINT)edid.size();
    mi.MonitorDescription.pData = edid.data();
    mi.MonitorContainerId = kMonitorContainerId;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    IDARG_IN_MONITORCREATE in{};
    in.ObjectAttributes = &attr;
    in.pMonitorInfo = &mi;
    IDARG_OUT_MONITORCREATE out{};
    NTSTATUS st = IddCxMonitorCreate(adapter, &in, &out);
    tdlog("plug %ux%u@%u: IddCxMonitorCreate 0x%08lX", want.w, want.h, want.hz, st);
    if (!NT_SUCCESS(st)) return st;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        g.monitor = out.MonitorObject;
        g.plugged = want;
    }
    IDARG_OUT_MONITORARRIVAL arrival{};
    st = IddCxMonitorArrival(out.MonitorObject, &arrival);
    tdlog("IddCxMonitorArrival 0x%08lX (os target %u)", st, arrival.OsTargetId);
    if (!NT_SUCCESS(st)) {
        std::lock_guard<std::mutex> lk(g.mu);
        g.monitor = nullptr;
    }
    return st;
}

// ----------------------------------------------------------------------------- IddCx callbacks

NTSTATUS EvtAdapterInitFinished(IDDCX_ADAPTER, const IDARG_IN_ADAPTER_INIT_FINISHED* in) {
    tdlog("adapter init finished 0x%08lX", in->AdapterInitStatus);
    if (!NT_SUCCESS(in->AdapterInitStatus)) return STATUS_SUCCESS;
    std::lock_guard<std::mutex> op(g.opMu);
    {
        std::lock_guard<std::mutex> lk(g.mu);
        g.adapterReady = true;
    }
    doPlug();
    return STATUS_SUCCESS;
}

NTSTATUS EvtAdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* in) {
    for (UINT i = 0; i < in->PathCount; i++) {
        const IDDCX_PATH& p = in->pPaths[i];
        const auto& s = p.TargetVideoSignalInfo;
        tdlog("commit modes: path %u flags 0x%x %ux%u @ %u/%u", i, (unsigned)p.Flags, s.activeSize.cx,
              s.activeSize.cy, s.vSyncFreq.Numerator, s.vSyncFreq.Denominator);
    }
    if (in->PathCount == 0) tdlog("commit modes: no paths");
    UINT hz = 0;
    for (UINT i = 0; i < in->PathCount; i++) {
        const auto& f = in->pPaths[i].TargetVideoSignalInfo.vSyncFreq;
        if ((in->pPaths[i].Flags & IDDCX_PATH_FLAGS_ACTIVE) && f.Denominator) hz = (f.Numerator + f.Denominator / 2) / f.Denominator;
    }
    g_activeHz = hz;
    return STATUS_SUCCESS;
}

// Called with our own EDID. We ignore its timings and report the tablet's modes.
NTSTATUS EvtParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* in, IDARG_OUT_PARSEMONITORDESCRIPTION* out) {
    Mode m;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        m = g.mode;
    }
    auto modes = modeList(m);
    tdlog("parse monitor description: %u bytes, buffer %u, %zu modes", in->MonitorDescription.DataSize,
          in->MonitorModeBufferInputCount, modes.size());
    out->MonitorModeBufferOutputCount = (UINT)modes.size();
    out->PreferredMonitorModeIdx = 0;
    if (in->MonitorModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->MonitorModeBufferInputCount < modes.size()) return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < modes.size(); i++) {
        IDDCX_MONITOR_MODE& mm = in->pMonitorModes[i];
        mm.Size = sizeof(mm);
        mm.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        mm.MonitorVideoSignalInfo = signalInfo(modes[i], true);
    }
    return STATUS_SUCCESS;
}

NTSTATUS EvtMonitorGetDefaultModes(IDDCX_MONITOR, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* in,
                                   IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* out) {
    Mode m;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        m = g.mode;
    }
    auto modes = modeList(m);
    tdlog("get default modes: buffer %u", in->DefaultMonitorModeBufferInputCount);
    out->DefaultMonitorModeBufferOutputCount = (UINT)modes.size();
    out->PreferredMonitorModeIdx = 0;
    if (in->DefaultMonitorModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->DefaultMonitorModeBufferInputCount < modes.size()) return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < modes.size(); i++) {
        IDDCX_MONITOR_MODE& mm = in->pDefaultMonitorModes[i];
        mm.Size = sizeof(mm);
        mm.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        mm.MonitorVideoSignalInfo = signalInfo(modes[i], true);
    }
    return STATUS_SUCCESS;
}

NTSTATUS EvtMonitorQueryTargetModes(IDDCX_MONITOR, const IDARG_IN_QUERYTARGETMODES* in,
                                    IDARG_OUT_QUERYTARGETMODES* out) {
    Mode m;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        m = g.mode;
    }
    auto modes = modeList(m);
    tdlog("query target modes: buffer %u", in->TargetModeBufferInputCount);
    out->TargetModeBufferOutputCount = (UINT)modes.size();
    if (in->TargetModeBufferInputCount == 0) return STATUS_SUCCESS;
    if (in->TargetModeBufferInputCount < modes.size()) return STATUS_BUFFER_TOO_SMALL;
    for (size_t i = 0; i < modes.size(); i++) {
        IDDCX_TARGET_MODE& tm = in->pTargetModes[i];
        tm.Size = sizeof(tm);
        tm.TargetVideoSignalInfo.targetVideoSignalInfo = signalInfo(modes[i], false);
        tm.RequiredBandwidth = (UINT64)modes[i].w * modes[i].h * modes[i].hz;
    }
    return STATUS_SUCCESS;
}

NTSTATUS EvtMonitorAssignSwapChain(IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN* in) {
    tdlog("assign swapchain (render adapter %08lX:%08lX)", in->RenderAdapterLuid.HighPart,
          in->RenderAdapterLuid.LowPart);
    auto p = std::make_unique<SwapChainProcessor>(monitor, in->hSwapChain, in->RenderAdapterLuid, in->hNextSurfaceAvailable);
    std::unique_ptr<SwapChainProcessor> old;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        old = std::move(g.processor);
        g.processor = std::move(p);
    }
    return STATUS_SUCCESS;  // `old` (if any) is stopped here, outside the lock
}

NTSTATUS EvtMonitorUnassignSwapChain(IDDCX_MONITOR) {
    tdlog("unassign swapchain");
    std::unique_ptr<SwapChainProcessor> old;
    {
        std::lock_guard<std::mutex> lk(g.mu);
        old = std::move(g.processor);
    }
    return STATUS_SUCCESS;
}

VOID EvtDeviceIoControl(WDFDEVICE, WDFREQUEST request, size_t outLen, size_t inLen, ULONG code) {
    if (code == IOCTL_TD_GETLOG) {
        void* buf = nullptr;
        size_t len = 0;
        NTSTATUS st = outLen ? WdfRequestRetrieveOutputBuffer(request, 1, &buf, &len) : STATUS_BUFFER_TOO_SMALL;
        size_t n = 0;
        if (NT_SUCCESS(st)) {
            std::lock_guard<std::mutex> lk(g_logMu);
            n = g_log.size() < len ? g_log.size() : len;
            memcpy(buf, g_log.data() + (g_log.size() - n), n);  // newest part if the buffer is short
        }
        WdfRequestCompleteWithInformation(request, st, n);
        return;
    }
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    std::lock_guard<std::mutex> op(g.opMu);
    if (code == IOCTL_TD_PLUG) {
        TD_PLUG_ARGS* args = nullptr;
        st = inLen >= sizeof(TD_PLUG_ARGS)
                 ? WdfRequestRetrieveInputBuffer(request, sizeof(TD_PLUG_ARGS), (PVOID*)&args, nullptr)
                 : STATUS_BUFFER_TOO_SMALL;
        if (NT_SUCCESS(st)) {
            if (args->width < 640 || args->height < 480 || args->width > 7680 || args->height > 7680 ||
                args->refreshHz < 24 || args->refreshHz > 240) {
                st = STATUS_INVALID_PARAMETER;
            } else {
                {
                    std::lock_guard<std::mutex> lk(g.mu);
                    g.mode = {args->width & ~1u, args->height & ~1u, args->refreshHz};
                    g.wantPlugged = true;
                    g.owner = WdfRequestGetFileObject(request);  // only this handle's close unplugs
                }
                st = doPlug();
            }
        }
    } else if (code == IOCTL_TD_UNPLUG) {
        {
            std::lock_guard<std::mutex> lk(g.mu);
            g.wantPlugged = false;
        }
        doUnplug();
        st = STATUS_SUCCESS;
    }
    WdfRequestComplete(request, st);
}

// ----------------------------------------------------------------------------- WDF callbacks

VOID EvtFileCleanup(WDFFILEOBJECT file) {
    // The handle that plugged the monitor was closed (host exited or crashed): take the monitor away.
    // Other handles (diagnostics such as `vmtest log`) don't affect it.
    std::lock_guard<std::mutex> op(g.opMu);
    {
        std::lock_guard<std::mutex> lk(g.mu);
        if (file != g.owner) return;
        g.owner = nullptr;
        g.wantPlugged = false;
    }
    doUnplug();
}

NTSTATUS EvtDeviceD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE) {
    IDDCX_ENDPOINT_VERSION ver{};
    ver.Size = sizeof(ver);
    ver.MajorVer = 1;

    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = sizeof(caps);
    caps.MaxMonitorsSupported = 1;
    // Same units as IDDCX_TARGET_MODE::RequiredBandwidth (pixels per second). Windows rejects every mode whose
    // bandwidth exceeds this, so 0 here means "no mode fits". Allow up to 8K @ 240 Hz.
    caps.MaxDisplayPipelineRate = 7680ull * 4320ull * 240ull;
    caps.EndPointDiagnostics.Size = sizeof(caps.EndPointDiagnostics);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = L"Tabula";
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"Tabula";
    caps.EndPointDiagnostics.pEndPointModelName = L"Virtual Monitor";
    caps.EndPointDiagnostics.pFirmwareVersion = &ver;
    caps.EndPointDiagnostics.pHardwareVersion = &ver;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    IDARG_IN_ADAPTER_INIT in{};
    in.WdfDevice = device;
    in.pCaps = &caps;
    in.ObjectAttributes = &attr;
    IDARG_OUT_ADAPTER_INIT out{};
    NTSTATUS st = IddCxAdapterInitAsync(&in, &out);
    tdlog("D0 entry: IddCxAdapterInitAsync 0x%08lX", st);
    if (NT_SUCCESS(st)) {
        std::lock_guard<std::mutex> lk(g.mu);
        g.adapter = out.AdapterObject;
    }
    return st;
}

NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = EvtDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, WDF_NO_EVENT_CALLBACK, WDF_NO_EVENT_CALLBACK, EvtFileCleanup);
    WdfDeviceInitSetFileObjectConfig(init, &fileCfg, WDF_NO_OBJECT_ATTRIBUTES);

    IDD_CX_CLIENT_CONFIG cfg;
    IDD_CX_CLIENT_CONFIG_INIT(&cfg);
    cfg.EvtIddCxDeviceIoControl = EvtDeviceIoControl;
    cfg.EvtIddCxAdapterInitFinished = EvtAdapterInitFinished;
    cfg.EvtIddCxAdapterCommitModes = EvtAdapterCommitModes;
    cfg.EvtIddCxParseMonitorDescription = EvtParseMonitorDescription;
    cfg.EvtIddCxMonitorGetDefaultDescriptionModes = EvtMonitorGetDefaultModes;
    cfg.EvtIddCxMonitorQueryTargetModes = EvtMonitorQueryTargetModes;
    cfg.EvtIddCxMonitorAssignSwapChain = EvtMonitorAssignSwapChain;
    cfg.EvtIddCxMonitorUnassignSwapChain = EvtMonitorUnassignSwapChain;
    NTSTATUS st = IddCxDeviceInitConfig(init, &cfg);
    if (!NT_SUCCESS(st)) return st;

    WDFDEVICE device = nullptr;
    st = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &device);
    if (!NT_SUCCESS(st)) return st;

    st = WdfDeviceCreateDeviceInterface(device, &GUID_TABLETDISPLAY_INTERFACE, nullptr);
    if (!NT_SUCCESS(st)) return st;

    {
        std::lock_guard<std::mutex> lk(g.mu);
        g.device = device;
    }
    return IddCxDeviceInitialize(device);
}

}  // namespace

extern "C" DRIVER_INITIALIZE DriverEntry;

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath) {
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
