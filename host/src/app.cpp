#include "app.h"

#include <shlobj.h>

#include <cstdarg>
#include <mutex>

std::atomic<bool> g_quit{false};
std::atomic<bool> g_restart{false};
std::atomic<bool> g_reinstallApp{false};

namespace {
std::mutex g_statusMu;
std::string g_status = "Starting...";
std::mutex g_logMu;
FILE* g_logFile = nullptr;
}  // namespace

std::string utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring appDataDir(bool local) {
    PWSTR base = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(local ? FOLDERID_LocalAppData : FOLDERID_RoamingAppData, 0, nullptr, &base))) {
        dir = std::wstring(base) + L"\\Tabula";
        CoTaskMemFree(base);
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return dir;
}

std::wstring logPath() { return appDataDir(true) + L"\\tabula.log"; }

// ---------------------------------------------------------------- logging

void logLine(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_logMu);
    std::fprintf(stderr, "%s\n", buf);
    std::fflush(stderr);
    if (!g_logFile) {
        std::wstring p = logPath();
        // Keep the log small: start over when it grows past 4 MB (the previous one is kept as .old).
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeLow > (4u << 20))
            MoveFileExW(p.c_str(), (p + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
        g_logFile = _wfopen(p.c_str(), L"a");
    }
    if (g_logFile) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::fprintf(g_logFile, "%02d:%02d:%02d.%03d %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, buf);
        std::fflush(g_logFile);
    }
}

// ---------------------------------------------------------------- status

void setStatus(const std::string& line);  // defined in tray.cpp (also notifies the tray)

std::string getStatus() {
    std::lock_guard<std::mutex> lk(g_statusMu);
    return g_status;
}

void storeStatus(const std::string& line) {
    std::lock_guard<std::mutex> lk(g_statusMu);
    g_status = line;
}

// ---------------------------------------------------------------- PC settings

namespace {
std::wstring iniPath() { return appDataDir(false) + L"\\settings.ini"; }

std::wstring readIni(const wchar_t* key, const wchar_t* def) {
    wchar_t buf[256];
    GetPrivateProfileStringW(L"host", key, def, buf, 256, iniPath().c_str());
    return buf;
}
}  // namespace

PcSettings PcSettings::load() {
    PcSettings s;
    std::wstring e = readIni(L"encoder", L"auto"), t = readIni(L"transport", L"auto");
    s.encoder = e == L"nvenc" ? EncoderBackend::NvEnc : e == L"mf" ? EncoderBackend::MediaFoundation
                                                                     : EncoderBackend::Auto;
    s.transport = t == L"usb" ? Transport::Usb : t == L"adb" ? Transport::Adb : Transport::Auto;
    s.serial = utf8(readIni(L"device", L""));
    return s;
}

void PcSettings::save() const {
    std::wstring p = iniPath();
    WritePrivateProfileStringW(L"host", L"encoder",
                               encoder == EncoderBackend::NvEnc ? L"nvenc"
                               : encoder == EncoderBackend::MediaFoundation ? L"mf" : L"auto", p.c_str());
    WritePrivateProfileStringW(L"host", L"transport",
                               transport == Transport::Usb ? L"usb" : transport == Transport::Adb ? L"adb" : L"auto",
                               p.c_str());
    WritePrivateProfileStringW(L"host", L"device", wide(serial).c_str(), p.c_str());
}

// ---------------------------------------------------------------- start with Windows

static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

bool startWithWindows() {
    wchar_t buf[MAX_PATH * 2];
    DWORD size = sizeof(buf);
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"Tabula", RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS;
}

void setStartWithWindows(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
        RegSetValueExW(k, L"Tabula", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"Tabula");
    }
    RegCloseKey(k);
}

// ---------------------------------------------------------------- bundled app

std::wstring exeDir() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring d = exe;
    return d.substr(0, d.find_last_of(L"\\/"));
}

namespace {
std::string runCapture(const std::string& cmd) {
    std::string out;
    if (FILE* p = _popen((cmd + " 2>&1").c_str(), "r")) {
        char buf[512];
        while (fgets(buf, sizeof(buf), p)) out += buf;
        _pclose(p);
    }
    return out;
}
}  // namespace

bool ensureAppOnDevice(bool force) {
    std::wstring apk = exeDir() + L"\\Tabula.apk";
    if (GetFileAttributesW(apk.c_str()) == INVALID_FILE_ATTRIBUTES) return true;  // dev build: nothing bundled
    if (!force) {
        std::string info = runCapture("adb shell dumpsys package app.tabula");
        if (info.find("versionName=" TABULA_VERSION) != std::string::npos) return true;  // up to date
        LOG(info.find("versionName=") == std::string::npos ? "Tabula app not on the device: installing it"
                                                           : "Tabula app on the device is another version: updating it");
    }
    setStatus("Installing the Tabula app on the device...");
    std::string out = runCapture("adb install -r \"" + utf8(apk) + "\"");
    if (out.find("Success") != std::string::npos) {
        LOG("app installed");
        return true;
    }
    LOG("app install failed: %s", out.c_str());
    if (out.find("INSTALL_FAILED_UPDATE_INCOMPATIBLE") != std::string::npos)
        setStatus("App install failed: uninstall the old Tabula app on the device first");
    else
        setStatus("App install failed (see log)");
    return false;
}
