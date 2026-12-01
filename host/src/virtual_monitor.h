#pragma once
#include "common.h"

#include <string>

// Talks to our virtual display driver (driver/). While plugged, Windows sees an extra monitor with the
// requested mode; closing the handle (or this process exiting) unplugs it.
class VirtualMonitor {
public:
    ~VirtualMonitor() { close(); }
    // Returns false if the driver isn't installed or refused the request.
    bool plug(unsigned w, unsigned h, unsigned hz);
    void close();
    bool active() const { return h_ != INVALID_HANDLE_VALUE; }

    // GDI device name (e.g. \\.\DISPLAY15) of our monitor while Windows has it in the desktop, else empty.
    // Found by identity (monitor name "Tabula" on an indirect display), so it works at any resolution the
    // user picked for it in Display settings.
    static std::wstring activeGdiName();

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};
