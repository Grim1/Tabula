#pragma once
#include "common.h"

// Talks to our virtual display driver (driver/). While plugged, Windows sees an extra monitor with the
// requested mode; closing the handle (or this process exiting) unplugs it.
class VirtualMonitor {
public:
    ~VirtualMonitor() { close(); }
    // Returns false if the driver isn't installed or refused the request.
    bool plug(unsigned w, unsigned h, unsigned hz);
    void close();
    bool active() const { return h_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};
