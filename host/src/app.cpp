#include "app.h"

#include <shlobj.h>

#include <algorithm>
#include <cstdarg>
#include <mutex>
#include <vector>

std::atomic<bool> g_quit{false};
std::atomic<bool> g_restart{false};
std::atomic<bool> g_reinstallApp{false};

namespace {
std::mutex g_statusMu;
std::string g_status = "Starting...";
std::mutex g_logMu;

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
    // Console / redirected output, only if this process actually has one (a tray app started from Explorer
    // doesn't, and the C runtime's stderr is then unusable).
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE && GetFileType(err) != FILE_TYPE_UNKNOWN) {
        std::fprintf(stderr, "%s\n", buf);
        std::fflush(stderr);
    }
    // The log file, written with the Windows API directly (shared, so it can be read while Tabula runs).
    // Size-capped: past kLogMax it becomes tabula.log.old (replacing the previous one) and a new file starts, also
    // while running (Tabula usually runs for days), so disk use never exceeds about twice the cap.
    static const uint64_t kLogMax = [] {  // TD_LOG_MAX_KB overrides the cap (for testing the rotation)
        const char* e = std::getenv("TD_LOG_MAX_KB");
        return e && atoi(e) > 0 ? (uint64_t)atoi(e) << 10 : 4ull << 20;
    }();
    static HANDLE file = INVALID_HANDLE_VALUE;
    static uint64_t size = 0;
    std::wstring p = logPath();
    auto open = [&]() {
        file = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        LARGE_INTEGER sz{};
        size = (file != INVALID_HANDLE_VALUE && GetFileSizeEx(file, &sz)) ? (uint64_t)sz.QuadPart : 0;
    };
    auto write = [&](const char* fmt2, const char* text) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        char line[2200];
        int n = std::snprintf(line, sizeof(line), fmt2, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
                              t.wMilliseconds, text);
        DWORD written = 0;
        if (n > 0) {
            WriteFile(file, line, (DWORD)std::min<int>(n, (int)sizeof(line) - 1), &written, nullptr);
            size += written;
        }
    };
    static const char* kLine = "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\r\n";
    if (file == INVALID_HANDLE_VALUE) {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa) &&
            ((uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) > kLogMax)
            MoveFileExW(p.c_str(), (p + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
        open();
    } else if (size > kLogMax) {
        CloseHandle(file);
        MoveFileExW(p.c_str(), (p + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
        open();
        if (file != INVALID_HANDLE_VALUE) write(kLine, "Tabula " TABULA_VERSION " (log continued; older lines are in tabula.log.old)");
    }
    if (file != INVALID_HANDLE_VALUE) write(kLine, buf);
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
    runQuiet(cmd, &out);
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

// ---------------------------------------------------------------- windowless commands

int runQuiet(const std::string& cmd, std::string* out) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    // Hand the child only these two handles (nothing else of ours leaks into adb's long-lived server).
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)attrBuf.data();
    InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize);
    HANDLE inherit[2] = {wr, nul};
    UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    std::wstring line = L"cmd.exe /d /s /c \"" + wide(cmd) + L"\"";
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    CloseHandle(wr);  // our copy: the pipe ends when the child (and its children) close theirs
    CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        return -1;
    }
    // Read until the child exits. adb may leave its background server holding the pipe, so stop reading once the
    // command itself has finished and nothing more is waiting.
    char buf[4096];
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr)) break;  // pipe closed
        if (avail) {
            DWORD got = 0;
            if (!ReadFile(rd, buf, sizeof(buf), &got, nullptr) || !got) break;
            if (out) out->append(buf, got);
            continue;
        }
        if (WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0) {
            // Drain anything written just before exit.
            while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
                DWORD got = 0;
                if (!ReadFile(rd, buf, sizeof(buf), &got, nullptr) || !got) break;
                if (out) out->append(buf, got);
            }
            break;
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}
