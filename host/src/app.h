#pragma once
// App-wide pieces shared by the streaming service and the tray UI.
#include "common.h"

#include <atomic>
#include <string>

#include "encoder.h"

// Set by the tray: quit the app / end the current session and re-read the PC settings /
// (re)install the Tabula app on the device before connecting.
extern std::atomic<bool> g_quit;
extern std::atomic<bool> g_restart;
extern std::atomic<bool> g_reinstallApp;

// The installed layout ships adb.exe and Tabula.apk next to tabula.exe.
std::wstring exeDir();
// Installs the bundled Tabula.apk if the device lacks the app or has another version (or force).
// Returns false only if an install was needed and failed.
bool ensureAppOnDevice(bool force);

// Status shown in the tray tooltip and menu (thread-safe).
void setStatus(const std::string& line);
std::string getStatus();

// PC-side settings (%APPDATA%\Tabula\settings.ini). The device-side ones live in the tablet app.
struct PcSettings {
    enum class Transport { Auto, Usb, Adb };
    EncoderBackend encoder = EncoderBackend::Auto;
    Transport transport = Transport::Auto;
    std::string serial;  // adb serial of the device to use; empty = the first one found
    static PcSettings load();
    void save() const;
};

// "Start with Windows" (HKCU Run key; no admin needed).
bool startWithWindows();
void setStartWithWindows(bool on);

// Runs a command line (through cmd.exe, so redirections work) without any window. Returns the exit code, or -1
// if it couldn't start. If out is given, it receives stdout and stderr.
int runQuiet(const std::string& cmd, std::string* out = nullptr);

std::wstring appDataDir(bool local);  // %APPDATA%\Tabula or %LOCALAPPDATA%\Tabula (created)
std::wstring logPath();
std::string utf8(const std::wstring& w);
std::wstring wide(const std::string& s);
