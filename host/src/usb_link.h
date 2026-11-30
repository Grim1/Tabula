#pragma once
#include "common.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <string>

// Direct TCP over the USB cable (RNDIS networking) instead of the adb tunnel. Lower and steadier latency, but
// it needs root on the tablet: the host uses adb + su to switch the tablet's USB mode to "rndis,adb" and to
// set up an IPv6 link-local route for that interface only. No DHCP, no gateway: Windows' internet routing is
// not touched. The tablet app listens on kDirectPort; the host connects to it.
struct UsbLink {
    enum Result { Ok, NoDevice, NoRoot, Failed };
    Result result = Failed;
    std::string tabletAddr;  // fe80::...
    unsigned ifIndex = 0;    // Windows interface index of the USB network adapter
    sockaddr_in6 sockaddr() const;
};

constexpr unsigned short kDirectPort = 47801;

// Prepares the link (idempotent; switching the USB mode drops adb for a few seconds the first time).
UsbLink setupUsbLink();

// Connects to the tablet app over the link. Returns INVALID_SOCKET if it isn't listening (yet).
SOCKET connectUsbLink(const UsbLink& link, int timeoutMs);
