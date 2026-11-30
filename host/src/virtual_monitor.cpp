#include "virtual_monitor.h"

#include <setupapi.h>
#include <initguid.h>

#include <vector>

#include "../../driver/src/TabletDisplayShared.h"

namespace {

std::wstring findInterfacePath() {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_TABLETDISPLAY_INTERFACE, nullptr, nullptr,
                                        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return {};
    std::wstring path;
    SP_DEVICE_INTERFACE_DATA ifd{sizeof(ifd)};
    if (SetupDiEnumDeviceInterfaces(set, nullptr, &GUID_TABLETDISPLAY_INTERFACE, 0, &ifd)) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        std::vector<uint8_t> buf(need);
        auto* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, nullptr)) path = detail->DevicePath;
    }
    SetupDiDestroyDeviceInfoList(set);
    return path;
}

}  // namespace

bool VirtualMonitor::plug(unsigned w, unsigned h, unsigned hz) {
    if (h_ == INVALID_HANDLE_VALUE) {
        std::wstring path = findInterfacePath();
        if (path.empty()) {
            LOG("virtual monitor driver not installed (driver\\install.ps1); streaming an existing monitor instead");
            return false;
        }
        h_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) {
            LOG("cannot open the virtual monitor driver: error %lu", GetLastError());
            return false;
        }
    }
    TD_PLUG_ARGS a{w, h, hz};
    DWORD ret = 0;
    if (!DeviceIoControl(h_, IOCTL_TD_PLUG, &a, sizeof(a), nullptr, 0, &ret, nullptr)) {
        LOG("virtual monitor plug failed: error %lu", GetLastError());
        close();
        return false;
    }
    LOG("virtual monitor plugged in: %ux%u @ %uHz", w, h, hz);
    return true;
}

void VirtualMonitor::close() {
    if (h_ == INVALID_HANDLE_VALUE) return;
    DWORD ret = 0;
    DeviceIoControl(h_, IOCTL_TD_UNPLUG, nullptr, 0, nullptr, 0, &ret, nullptr);
    CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
    LOG("virtual monitor unplugged");
}
