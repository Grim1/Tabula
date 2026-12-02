// Tray icon and menu. Runs on the main thread; the streaming service runs on its own thread.
#include "tray.h"

#include "app.h"  // windows.h first

#include <shellapi.h>

#include <cstring>
#include <vector>

namespace {

constexpr UINT WM_TRAY = WM_APP + 1, WM_STATUS = WM_APP + 2;
enum : UINT {
    ID_STATUS = 1,
    ID_ENC_AUTO = 10, ID_ENC_NVENC, ID_ENC_MF,
    ID_TR_AUTO = 20, ID_TR_USB, ID_TR_ADB,
    ID_DEV_FIRST = 30, ID_DEV_BASE = 31,  // 31.. = devices from `adb devices -l`
    ID_STARTUP = 100, ID_LOG, ID_QUIT, ID_REINSTALL,
};

HWND g_wnd = nullptr;
NOTIFYICONDATAW g_nid{};
UINT g_taskbarCreated = 0;
std::vector<std::string> g_devSerials;


struct AdbDevice {
    std::string serial, model;
};

std::vector<AdbDevice> listDevices() {
    std::vector<AdbDevice> out;
    std::string text;
    runQuiet("adb devices -l 2>nul", &text);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        std::string lineStr = text.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        pos = eol == std::string::npos ? text.size() : eol + 1;
        const char* line = lineStr.c_str();
        char serial[128], state[64];
        if (std::sscanf(line, "%127s %63s", serial, state) != 2 || std::strcmp(state, "device") != 0) continue;
        AdbDevice d{serial, serial};
        if (const char* m = std::strstr(line, "model:")) {
            std::string model;
            for (m += 6; *m && *m != ' ' && *m != '\r' && *m != '\n'; m++) model += *m == '_' ? ' ' : *m;
            d.model = model;
        }
        out.push_back(d);
    }
    return out;
}

void updateTooltip() {
    std::wstring tip = L"Tabula " + wide(TABULA_VERSION) + L"\n" + wide(getStatus());
    wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

void addIcon() {
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void showMenu() {
    PcSettings s = PcSettings::load();
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | MF_GRAYED, 0, (L"Tabula " + wide(TABULA_VERSION)).c_str());  // so it's easy to find
    AppendMenuW(m, MF_STRING | MF_GRAYED, ID_STATUS, wide(getStatus()).c_str());
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);

    HMENU enc = CreatePopupMenu();
    AppendMenuW(enc, MF_STRING | (s.encoder == EncoderBackend::Auto ? MF_CHECKED : 0), ID_ENC_AUTO,
                L"Auto (NVENC if available)");
    AppendMenuW(enc, MF_STRING | (s.encoder == EncoderBackend::NvEnc ? MF_CHECKED : 0), ID_ENC_NVENC, L"NVIDIA NVENC");
    AppendMenuW(enc, MF_STRING | (s.encoder == EncoderBackend::MediaFoundation ? MF_CHECKED : 0), ID_ENC_MF,
                L"Media Foundation (any GPU)");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)enc, L"Encoder");

    HMENU tr = CreatePopupMenu();
    AppendMenuW(tr, MF_STRING | (s.transport == PcSettings::Transport::Auto ? MF_CHECKED : 0), ID_TR_AUTO,
                L"Auto (USB network if rooted)");
    AppendMenuW(tr, MF_STRING | (s.transport == PcSettings::Transport::Usb ? MF_CHECKED : 0), ID_TR_USB,
                L"USB network (rooted devices)");
    AppendMenuW(tr, MF_STRING | (s.transport == PcSettings::Transport::Adb ? MF_CHECKED : 0), ID_TR_ADB,
                L"adb tunnel (any device)");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)tr, L"Connection");

    HMENU dev = CreatePopupMenu();
    AppendMenuW(dev, MF_STRING | (s.serial.empty() ? MF_CHECKED : 0), ID_DEV_FIRST, L"First connected device");
    auto devices = listDevices();
    g_devSerials.clear();
    bool chosenPresent = false;
    for (size_t i = 0; i < devices.size() && i < 50; i++) {
        bool chosen = devices[i].serial == s.serial;
        chosenPresent |= chosen;
        std::string label = devices[i].model + "  (" + devices[i].serial + ")";
        AppendMenuW(dev, MF_STRING | (chosen ? MF_CHECKED : 0), ID_DEV_BASE + (UINT)i, wide(label).c_str());
        g_devSerials.push_back(devices[i].serial);
    }
    if (!s.serial.empty() && !chosenPresent)
        AppendMenuW(dev, MF_STRING | MF_GRAYED | MF_CHECKED, 0, wide(s.serial + "  (not connected)").c_str());
    if (devices.empty()) AppendMenuW(dev, MF_STRING | MF_GRAYED, 0, L"No devices found (USB debugging on?)");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)dev, L"Device");

    if (GetFileAttributesW((exeDir() + L"\\Tabula.apk").c_str()) != INVALID_FILE_ATTRIBUTES)
        AppendMenuW(m, MF_STRING, ID_REINSTALL, L"Reinstall app on device");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (startWithWindows() ? MF_CHECKED : 0), ID_STARTUP, L"Start with Windows");
    AppendMenuW(m, MF_STRING, ID_LOG, L"Open log");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_QUIT, L"Quit Tabula");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_wnd);  // so the menu closes when clicking elsewhere
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, g_wnd, nullptr);
    DestroyMenu(m);

    auto apply = [&](PcSettings n) {
        n.save();
        g_restart = true;  // the service picks the new settings up for the next session
    };
    switch (cmd) {
        case ID_ENC_AUTO: s.encoder = EncoderBackend::Auto; apply(s); break;
        case ID_ENC_NVENC: s.encoder = EncoderBackend::NvEnc; apply(s); break;
        case ID_ENC_MF: s.encoder = EncoderBackend::MediaFoundation; apply(s); break;
        case ID_TR_AUTO: s.transport = PcSettings::Transport::Auto; apply(s); break;
        case ID_TR_USB: s.transport = PcSettings::Transport::Usb; apply(s); break;
        case ID_TR_ADB: s.transport = PcSettings::Transport::Adb; apply(s); break;
        case ID_DEV_FIRST: s.serial.clear(); apply(s); break;
        case ID_STARTUP: setStartWithWindows(!startWithWindows()); break;
        case ID_REINSTALL:
            g_reinstallApp = true;
            g_restart = true;
            break;
        case ID_LOG: ShellExecuteW(nullptr, L"open", logPath().c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case ID_QUIT:
            g_quit = true;
            PostQuitMessage(0);
            break;
        default:
            if (cmd >= ID_DEV_BASE && cmd < ID_DEV_BASE + g_devSerials.size()) {
                s.serial = g_devSerials[cmd - ID_DEV_BASE];
                apply(s);
            }
    }
}

LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TRAY) {
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP || lp == WM_CONTEXTMENU) showMenu();
        return 0;
    }
    if (msg == WM_STATUS) {
        updateTooltip();
        return 0;
    }
    if (msg == g_taskbarCreated && g_taskbarCreated) {  // Explorer restarted: put the icon back
        addIcon();
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

}  // namespace

void storeStatus(const std::string& line);  // app.cpp

void setStatus(const std::string& line) {
    storeStatus(line);
    LOG("status: %s", line.c_str());
    if (g_wnd) PostMessageW(g_wnd, WM_STATUS, 0, 0);
}

int runTray() {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"TabulaTray";
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"Tabula", 0, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_wnd;
    g_nid.uID = 1;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                    GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    std::wstring tip = L"Tabula " + wide(TABULA_VERSION) + L"\n" + wide(getStatus());
    wcsncpy_s(g_nid.szTip, tip.c_str(), _TRUNCATE);
    addIcon();

    MSG m;
    while (!g_quit && GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    DestroyWindow(g_wnd);
    g_wnd = nullptr;
    return 0;
}
