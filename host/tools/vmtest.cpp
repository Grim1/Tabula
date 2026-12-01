// Diagnostic: plug the virtual monitor at a mode and ask Windows whether it can be added to the desktop.
// Usage: vmtest W H HZ [apply]   (without "apply" it only validates; the screens are not touched)
#include <windows.h>
#include <setupapi.h>
#include <initguid.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>
#include "../../driver/src/TabletDisplayShared.h"

static std::wstring findIf() {
    HDEVINFO s = SetupDiGetClassDevsW(&GUID_TABLETDISPLAY_INTERFACE, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    std::wstring p;
    SP_DEVICE_INTERFACE_DATA d{sizeof(d)};
    if (SetupDiEnumDeviceInterfaces(s, nullptr, &GUID_TABLETDISPLAY_INTERFACE, 0, &d)) {
        DWORD n = 0;
        SetupDiGetDeviceInterfaceDetailW(s, &d, nullptr, 0, &n, nullptr);
        std::vector<BYTE> b(n);
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)b.data();
        det->cbSize = sizeof(*det);
        if (SetupDiGetDeviceInterfaceDetailW(s, &d, det, n, nullptr, nullptr)) p = det->DevicePath;
    }
    SetupDiDestroyDeviceInfoList(s);
    return p;
}

static std::wstring adapterName(LUID id) {
    DISPLAYCONFIG_ADAPTER_NAME n{};
    n.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    n.header.size = sizeof(n);
    n.header.adapterId = id;
    if (DisplayConfigGetDeviceInfo(&n.header)) return L"?";
    return n.adapterDevicePath;
}

static bool query(UINT32 flags, std::vector<DISPLAYCONFIG_PATH_INFO>& p, std::vector<DISPLAYCONFIG_MODE_INFO>& m) {
    UINT32 np = 0, nm = 0;
    if (GetDisplayConfigBufferSizes(flags, &np, &nm)) return false;
    p.resize(np);
    m.resize(nm);
    if (QueryDisplayConfig(flags, &np, p.data(), &nm, m.data(), nullptr)) return false;
    p.resize(np);
    m.resize(nm);
    return true;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "log")) {  // print the driver log only (doesn't plug or unplug)
        std::wstring p = findIf();
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, 0, nullptr);
        std::vector<char> log(48 * 1024);
        DWORD r = 0;
        if (h != INVALID_HANDLE_VALUE &&
            DeviceIoControl(h, IOCTL_TD_GETLOG, nullptr, 0, log.data(), (DWORD)log.size(), &r, nullptr))
            printf("%.*s", (int)r, log.data());
        return 0;
    }
    if (argc < 4) { printf("usage: vmtest W H HZ [apply] | vmtest log\n"); return 1; }
    TD_PLUG_ARGS a{(UINT)atoi(argv[1]), (UINT)atoi(argv[2]), (UINT)atoi(argv[3])};
    bool apply = argc > 4 && !strcmp(argv[4], "apply");
    std::wstring path = findIf();
    if (path.empty()) { printf("driver interface not found\n"); return 1; }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { printf("open failed %lu\n", GetLastError()); return 1; }
    DWORD r = 0;
    if (!DeviceIoControl(h, IOCTL_TD_PLUG, &a, sizeof(a), nullptr, 0, &r, nullptr)) { printf("plug failed %lu\n", GetLastError()); return 1; }
    printf("plugged %ux%u@%u\n", a.width, a.height, a.refreshHz);
    Sleep(2500);

    std::vector<DISPLAYCONFIG_PATH_INFO> all, act;
    std::vector<DISPLAYCONFIG_MODE_INFO> allm, actm;
    query(QDC_ALL_PATHS, all, allm);
    query(QDC_ONLY_ACTIVE_PATHS, act, actm);
    printf("active paths: %zu, all paths: %zu\n", act.size(), all.size());
    for (auto& p : act) {
        DISPLAYCONFIG_TARGET_DEVICE_NAME tn{};
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof(tn);
        tn.header.adapterId = p.targetInfo.adapterId;
        tn.header.id = p.targetInfo.id;
        DisplayConfigGetDeviceInfo(&tn.header);
        UINT32 si = p.sourceInfo.modeInfoIdx;
        if (si != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && si < actm.size()) {
            auto& sm = actm[si].sourceMode;
            printf("  active: '%ls' source %ux%u at (%d,%d), target %ux%u\n", tn.monitorFriendlyDeviceName, sm.width,
                   sm.height, sm.position.x, sm.position.y,
                   p.targetInfo.modeInfoIdx < actm.size()
                       ? actm[p.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo.activeSize.cx : 0,
                   p.targetInfo.modeInfoIdx < actm.size()
                       ? actm[p.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo.activeSize.cy : 0);
        }
    }
    const DISPLAYCONFIG_PATH_INFO* ours = nullptr;
    for (auto& p : all) {
        std::wstring an = adapterName(p.targetInfo.adapterId);
        if (an.find(L"ROOT#DISPLAY") == std::wstring::npos) continue;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tn{};
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof(tn);
        tn.header.adapterId = p.targetInfo.adapterId;
        tn.header.id = p.targetInfo.id;
        DisplayConfigGetDeviceInfo(&tn.header);
        printf("our path: src %u tgt %u available=%d active=%d tech=%d monitor='%ls'\n", p.sourceInfo.id, p.targetInfo.id,
               p.targetInfo.targetAvailable, !!(p.flags & DISPLAYCONFIG_PATH_ACTIVE), (int)tn.outputTechnology,
               tn.monitorFriendlyDeviceName);
        DISPLAYCONFIG_TARGET_PREFERRED_MODE pm{};
        pm.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_PREFERRED_MODE;
        pm.header.size = sizeof(pm);
        pm.header.adapterId = p.targetInfo.adapterId;
        pm.header.id = p.targetInfo.id;
        LONG e = DisplayConfigGetDeviceInfo(&pm.header);
        printf("  preferred mode: err=%ld %ux%u\n", e, pm.width, pm.height);
        if (!ours && p.targetInfo.targetAvailable) ours = &p;
    }
    if (!ours) { printf("no available path on our adapter\n"); all.clear(); }
    if (ours) {

    std::vector<DISPLAYCONFIG_PATH_INFO> np = act;
    DISPLAYCONFIG_PATH_INFO q = *ours;
    q.flags = DISPLAYCONFIG_PATH_ACTIVE;
    q.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    q.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    np.push_back(q);
    UINT32 f = SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
    LONG v = SetDisplayConfig((UINT32)np.size(), np.data(), (UINT32)actm.size(), actm.data(), f | SDC_VALIDATE);
    printf("validate add-our-path: %ld\n", v);
    LONG v2 = SetDisplayConfig(0, nullptr, 0, nullptr, SDC_VALIDATE | SDC_TOPOLOGY_EXTEND);
    printf("validate topology-extend: %ld\n", v2);
    if (apply) {
        LONG x = SetDisplayConfig((UINT32)np.size(), np.data(), (UINT32)actm.size(), actm.data(), f | SDC_APPLY | SDC_SAVE_TO_DATABASE);
        printf("apply: %ld\n", x);
        Sleep(4000);
        query(QDC_ONLY_ACTIVE_PATHS, act, actm);
        printf("active paths now: %zu\n", act.size());
        for (auto& m : actm)
            if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                printf("  source %ux%u at (%d,%d)\n", m.sourceMode.width, m.sourceMode.height, m.sourceMode.position.x, m.sourceMode.position.y);
        Sleep(4000);
    }
    }
    DeviceIoControl(h, IOCTL_TD_UNPLUG, nullptr, 0, nullptr, 0, &r, nullptr);
    Sleep(500);
    std::vector<char> log(48 * 1024);
    if (DeviceIoControl(h, IOCTL_TD_GETLOG, nullptr, 0, log.data(), (DWORD)log.size(), &r, nullptr))
        printf("---- driver log ----\n%.*s", (int)r, log.data());
    CloseHandle(h);
    printf("unplugged\n");
    return 0;
}
