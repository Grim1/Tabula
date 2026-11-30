#include "usb_link.h"

#include <iphlpapi.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace {

// Runs a command and returns its stdout (stderr discarded).
std::string run(const std::string& cmd) {
    std::string out;
    FILE* p = _popen((cmd + " 2>nul").c_str(), "r");
    if (!p) return out;
    char buf[512];
    while (fgets(buf, sizeof(buf), p)) out += buf;
    _pclose(p);
    return out;
}

bool adbOnline() { return run("adb get-state").find("device") != std::string::npos; }

bool waitAdb(int seconds) {
    for (int i = 0; i < seconds * 2; i++) {
        if (adbOnline()) return true;
        Sleep(500);
    }
    return false;
}

// Runs on the tablet as root. Brings the RNDIS interface up with IPv6 link-local only, and adds a routing
// table used just for that interface (Android's policy routing ignores interfaces it doesn't manage).
const char* kScript = R"(G=/config/usb_gadget/g1/functions/rndis.rndis
IF=$(cat $G/ifname)
MAC=$(cat $G/host_addr)
echo 0 > /proc/sys/net/ipv6/conf/$IF/disable_ipv6
ip link set $IF up
ip -6 route replace fe80::/64 dev $IF table 4780
ip -6 rule del pref 500 2>/dev/null
ip -6 rule del pref 501 2>/dev/null
ip -6 rule add oif $IF lookup 4780 pref 500
ip -6 rule add iif $IF lookup 4780 pref 501
A=
for i in 1 2 3 4 5 6 7 8 9 10; do
  A=$(ip -6 addr show dev $IF scope link | grep -o 'fe80::[0-9a-f:]*' | head -n 1)
  [ -n "$A" ] && break
  sleep 0.5
done
echo "TDLINK $IF $MAC $A"
)";

// Finds the Windows adapter whose MAC matches the tablet's host_addr and waits until it is up.
unsigned findAdapter(const std::string& macText, int seconds) {
    unsigned mac[6];
    if (std::sscanf(macText.c_str(), "%x:%x:%x:%x:%x:%x", &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]) != 6)
        return 0;
    for (int tries = 0; tries < seconds * 4; tries++) {
        ULONG size = 32 * 1024;
        std::vector<uint8_t> buf(size);
        auto* aa = (IP_ADAPTER_ADDRESSES*)buf.data();
        if (GetAdaptersAddresses(AF_INET6, GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_MULTICAST, nullptr, aa, &size) ==
            ERROR_BUFFER_OVERFLOW) {
            buf.resize(size);
            aa = (IP_ADAPTER_ADDRESSES*)buf.data();
            if (GetAdaptersAddresses(AF_INET6, GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_MULTICAST, nullptr, aa, &size))
                aa = nullptr;
        }
        for (auto* a = aa; a; a = a->Next) {
            if (a->PhysicalAddressLength != 6) continue;
            bool same = true;
            for (int i = 0; i < 6; i++) same = same && a->PhysicalAddress[i] == (BYTE)mac[i];
            if (same && a->OperStatus == IfOperStatusUp && a->FirstUnicastAddress) return a->Ipv6IfIndex;
        }
        Sleep(250);
    }
    return 0;
}

}  // namespace

sockaddr_in6 UsbLink::sockaddr() const {
    sockaddr_in6 sa{};
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons(kDirectPort);
    inet_pton(AF_INET6, tabletAddr.c_str(), &sa.sin6_addr);
    sa.sin6_scope_id = ifIndex;
    return sa;
}

UsbLink setupUsbLink() {
    UsbLink link;
    if (!adbOnline()) {
        link.result = UsbLink::NoDevice;
        return link;
    }
    if (run("adb shell su -c id").find("uid=0") == std::string::npos) {
        link.result = UsbLink::NoRoot;
        return link;
    }
    if (run("adb shell getprop sys.usb.config").rfind("rndis", 0) != 0) {
        LOG("switching the tablet's USB mode to network + adb (adb reconnects in a few seconds) ...");
        run("adb shell svc usb setFunctions rndis");
        Sleep(3000);
        if (!waitAdb(20)) {
            LOG("adb did not come back after switching the USB mode");
            return link;
        }
    }
    char tmp[MAX_PATH], path[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    std::snprintf(path, sizeof(path), "%std_usblink.sh", tmp);
    if (FILE* f = std::fopen(path, "wb")) {
        std::fputs(kScript, f);
        std::fclose(f);
    } else {
        return link;
    }
    run("adb push \"" + std::string(path) + "\" /data/local/tmp/td_usblink.sh");
    std::string out = run("adb shell \"su -c 'sh /data/local/tmp/td_usblink.sh'\"");
    size_t p = out.find("TDLINK ");
    if (p == std::string::npos) {
        LOG("USB network setup script failed: %s", out.c_str());
        return link;
    }
    char ifname[64] = {}, mac[64] = {}, addr[128] = {};
    std::sscanf(out.c_str() + p, "TDLINK %63s %63s %127s", ifname, mac, addr);
    if (std::strncmp(addr, "fe80::", 6) != 0) {
        LOG("tablet USB interface %s has no link-local address", ifname);
        return link;
    }
    link.tabletAddr = addr;
    link.ifIndex = findAdapter(mac, 10);
    if (!link.ifIndex) {
        LOG("no Windows network adapter with MAC %s is up (driver missing?)", mac);
        return link;
    }
    link.result = UsbLink::Ok;
    return link;
}

SOCKET connectUsbLink(const UsbLink& link, int timeoutMs) {
    SOCKET s = WSASocketW(AF_INET6, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                          WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);  // see main.cpp
    if (s == INVALID_SOCKET) return s;
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in6 sa = link.sockaddr();
    connect(s, (const ::sockaddr*)&sa, sizeof(sa));
    fd_set w, e;
    FD_ZERO(&w);
    FD_ZERO(&e);
    FD_SET(s, &w);
    FD_SET(s, &e);
    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    if (select(0, nullptr, &w, &e, &tv) != 1 || !FD_ISSET(s, &w)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    return s;
}
