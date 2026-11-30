#pragma once
// App-wide pieces shared by the streaming service and the tray UI.
#include "common.h"

#include <atomic>
#include <string>

#include "encoder.h"

// Set by the tray: quit the app / end the current session and re-read the PC settings.
extern std::atomic<bool> g_quit;
extern std::atomic<bool> g_restart;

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

std::wstring appDataDir(bool local);  // %APPDATA%\Tabula or %LOCALAPPDATA%\Tabula (created)
std::wstring logPath();
std::string utf8(const std::wstring& w);
std::wstring wide(const std::string& s);
