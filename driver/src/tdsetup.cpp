// tdsetup: creates/removes the root-enumerated "Tabula Virtual Display" device (what `devcon install`
// would do). Must run elevated.
//
//   tdsetup install <path\to\TabletDisplayDriver.inf>
//   tdsetup remove
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <devguid.h>
#include <cfgmgr32.h>

#include <cstdio>
#include <cwchar>
#include <string>

static const wchar_t kHwId[] = L"Root\\TabletDisplay";

static bool hasOurHwId(HDEVINFO set, SP_DEVINFO_DATA* dd) {
    wchar_t buf[512] = {};
    if (!SetupDiGetDeviceRegistryPropertyW(set, dd, SPDRP_HARDWAREID, nullptr, (BYTE*)buf, sizeof(buf) - 4, nullptr))
        return false;
    for (const wchar_t* p = buf; *p; p += wcslen(p) + 1)
        if (_wcsicmp(p, kHwId) == 0) return true;
    return false;
}

// Calls fn for every existing device (present or not) with our hardware id. Returns how many matched.
template <class Fn>
static int forEachOurDevice(Fn fn) {
    HDEVINFO set = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, 0);
    if (set == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    SP_DEVINFO_DATA dd{sizeof(dd)};
    for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &dd); i++) {
        if (hasOurHwId(set, &dd)) {
            n++;
            fn(set, &dd);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return n;
}

static int install(const wchar_t* infArg) {
    wchar_t inf[MAX_PATH];
    if (!GetFullPathNameW(infArg, MAX_PATH, inf, nullptr) || GetFileAttributesW(inf) == INVALID_FILE_ATTRIBUTES) {
        fwprintf(stderr, L"INF not found: %ls\n", infArg);
        return 1;
    }

    if (forEachOurDevice([](HDEVINFO, SP_DEVINFO_DATA*) {}) == 0) {
        HDEVINFO set = SetupDiCreateDeviceInfoList(&GUID_DEVCLASS_DISPLAY, nullptr);
        SP_DEVINFO_DATA dd{sizeof(dd)};
        if (!SetupDiCreateDeviceInfoW(set, L"Display", &GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DICD_GENERATE_ID, &dd)) {
            fwprintf(stderr, L"SetupDiCreateDeviceInfo failed: %lu\n", GetLastError());
            return 1;
        }
        wchar_t ids[64] = {};
        wcscpy_s(ids, kHwId);  // REG_MULTI_SZ: string + double terminator (rest of buffer is zero)
        if (!SetupDiSetDeviceRegistryPropertyW(set, &dd, SPDRP_HARDWAREID, (const BYTE*)ids,
                                               (DWORD)((wcslen(kHwId) + 2) * sizeof(wchar_t)))) {
            fwprintf(stderr, L"set hardware id failed: %lu\n", GetLastError());
            return 1;
        }
        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &dd)) {
            fwprintf(stderr, L"DIF_REGISTERDEVICE failed: %lu (run elevated)\n", GetLastError());
            return 1;
        }
        SetupDiDestroyDeviceInfoList(set);
        wprintf(L"created device %ls\n", kHwId);
    } else {
        wprintf(L"device %ls already exists, updating driver\n", kHwId);
    }

    BOOL reboot = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, kHwId, inf, INSTALLFLAG_FORCE, &reboot)) {
        DWORD e = GetLastError();
        fwprintf(stderr, L"UpdateDriverForPlugAndPlayDevices failed: 0x%08lX\n", e);
        if (e == (DWORD)ERROR_AUTHENTICODE_TRUST_NOT_ESTABLISHED || e == 0xE0000242)
            fwprintf(stderr, L"  -> the signing certificate is not trusted (run install.ps1, it imports it)\n");
        return 1;
    }
    wprintf(L"driver installed%ls\n", reboot ? L" (reboot required)" : L"");
    return 0;
}

static int remove() {
    int n = forEachOurDevice([](HDEVINFO set, SP_DEVINFO_DATA* dd) {
        BOOL reboot = FALSE;
        if (!DiUninstallDevice(nullptr, set, dd, 0, &reboot))
            fwprintf(stderr, L"DiUninstallDevice failed: %lu\n", GetLastError());
    });
    wprintf(L"removed %d device(s)\n", n);

    // Delete our package(s) from the driver store: the oem*.inf copies Windows made of our INF.
    wchar_t infDir[MAX_PATH];
    GetWindowsDirectoryW(infDir, MAX_PATH);
    wcscat_s(infDir, L"\\INF\\");
    std::wstring pattern = std::wstring(infDir) + L"oem*.inf";
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW(pattern.c_str(), &fd);
    int pkgs = 0;
    if (f != INVALID_HANDLE_VALUE) {
        do {
            std::wstring path = std::wstring(infDir) + fd.cFileName;
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            std::string text(64 * 1024, '\0');
            DWORD got = 0;
            ReadFile(h, text.data(), (DWORD)text.size(), &got, nullptr);
            CloseHandle(h);
            text.resize(got);
            if (text.find("Root\\TabletDisplay") == std::string::npos) continue;
            if (SetupUninstallOEMInfW(fd.cFileName, SUOI_FORCEDELETE, nullptr)) {
                wprintf(L"removed driver package %ls\n", fd.cFileName);
                pkgs++;
            } else {
                fwprintf(stderr, L"could not remove driver package %ls: %lu\n", fd.cFileName, GetLastError());
            }
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    if (pkgs == 0) wprintf(L"no driver package in the driver store\n");
    return 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && _wcsicmp(argv[1], L"install") == 0) return install(argv[2]);
    if (argc >= 2 && _wcsicmp(argv[1], L"remove") == 0) return remove();
    fwprintf(stderr, L"usage: tdsetup install <TabletDisplayDriver.inf> | tdsetup remove\n");
    return 1;
}
