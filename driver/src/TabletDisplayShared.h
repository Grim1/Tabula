// Shared between the virtual display driver and the host (tabletdisplay.exe).
#pragma once
#include <winioctl.h>
#include <guiddef.h>

// Device interface the host opens to control the virtual monitor.
// {6E2E6D52-6B9C-4D57-9F3B-3E5C1C2A7D41}
DEFINE_GUID(GUID_TABLETDISPLAY_INTERFACE, 0x6e2e6d52, 0x6b9c, 0x4d57, 0x9f, 0x3b, 0x3e, 0x5c, 0x1c, 0x2a, 0x7d, 0x41);

// Input: TD_PLUG_ARGS. Connects the virtual monitor with that mode as its preferred mode
// (re-plugs it if it is already connected with a different mode).
#define IOCTL_TD_PLUG   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900, METHOD_BUFFERED, FILE_ANY_ACCESS)
// Disconnects the virtual monitor. Closing the handle does the same.
#define IOCTL_TD_UNPLUG CTL_CODE(FILE_DEVICE_UNKNOWN, 0x901, METHOD_BUFFERED, FILE_ANY_ACCESS)
// Output: the driver's recent log as text (diagnostics).
#define IOCTL_TD_GETLOG CTL_CODE(FILE_DEVICE_UNKNOWN, 0x902, METHOD_BUFFERED, FILE_ANY_ACCESS)

struct TD_PLUG_ARGS {
    unsigned int width;
    unsigned int height;
    unsigned int refreshHz;
};
