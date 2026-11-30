#pragma once
#include "common.h"
#include "protocol.h"

#include <string>

// Injects the tablet's pen and finger input into Windows as real pen/touch pointers
// (Windows Ink: pressure, tilt, barrel button, eraser), mapped onto one monitor.
class InputInjector {
public:
    ~InputInjector();
    // deviceName (e.g. \\.\DISPLAY7) lets the mapping follow the monitor when it is moved in Display settings.
    bool init(RECT monitorRect, const wchar_t* deviceName = nullptr);
    void pen(const proto::PenMsg& m);
    void touch(const proto::TouchPt* pts, size_t n);
    // Lift any pen/fingers still down. Call from the injecting thread.
    void releaseAll();

private:
    POINT map(float x, float y) const;
    bool ensureDevices();
    bool triedCreate_ = false;

    void refreshRect() const;
    mutable RECT rect_{};
    std::wstring deviceName_;
    mutable ULONGLONG rectCheckedMs_ = 0;
    HSYNTHETICPOINTERDEVICE penDev_ = nullptr;
    HSYNTHETICPOINTERDEVICE touchDev_ = nullptr;
    bool penInRange_ = false;
    bool penDown_ = false;
    POINT lastPen_{};

    static constexpr int kMaxTouch = 10;
    struct Slot { bool used = false; uint32_t androidId = 0; POINT pt{}; float nx = 0, ny = 0; };
    Slot slots_[kMaxTouch];
    int errorsLogged_ = 0;
};
