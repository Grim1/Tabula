# Building Tabula from source

Everything builds on one Windows PC, with free tools. `installer\build.ps1` does it all in one step once the tools
and keys below are in place.

## Tools

| Tool | Used for | Notes |
|---|---|---|
| **Visual Studio 2019 Build Tools** (or newer), C++ workload | Host (`tabula.exe`), driver, `tdsetup.exe`, `vmtest.exe` | Includes CMake and Ninja. |
| **Windows Driver Kit headers/libraries** | Driver | The NuGet packages below; no WDK installer needed. |
| **Android Studio** | Its JDK (`jbr`), the Android SDK and `adb` | Gradle and the Android Gradle Plugin are fetched by the Gradle wrapper. |
| **PowerShell 7** (`pwsh`) | Build and install scripts | |
| **Inno Setup 7** | The installer | A per-user install is enough (no admin). |
| **Python 3 + Pillow** | Regenerating the icons only | `pip install pillow` |

### WDK packages

The driver compiles against Microsoft's NuGet packages, extracted (they're zip files) into
`%LOCALAPPDATA%\tabletdisplay-wdk`, each in a folder named after the package in lower case:

| Package (nuget.org), version 10.0.26100.6584 | Folder |
|---|---|
| `Microsoft.Windows.WDK.x64` | `%LOCALAPPDATA%\tabletdisplay-wdk\microsoft.windows.wdk.x64` |
| `Microsoft.Windows.SDK.CPP` | `%LOCALAPPDATA%\tabletdisplay-wdk\microsoft.windows.sdk.cpp` |
| `Microsoft.Windows.SDK.CPP.x64` | `%LOCALAPPDATA%\tabletdisplay-wdk\microsoft.windows.sdk.cpp.x64` |

## Signing keys

Two private keys, neither in the repository. **Back both up**; without the originals, builds are signed with
different keys and existing installs won't accept them as updates.

* **Driver signing certificate** (`CN=Tablet Display Driver Signing`), in your Windows certificate store
  (*Personal*). `driver\sign.ps1` creates it on first build if it's missing, which gives a *new* certificate.
  To build with the existing one on another PC, import the backup `.pfx` first. Back it up with:
  ```powershell
  pwsh -File driver\backup-key.ps1
  ```
* **Android release key**: `android\release.jks` + `android\keystore.properties` (git-ignored). Without them the
  release build is signed with the debug key. Devices that have the release-signed app then refuse it as an update
  (uninstall the app on the device first).

## Build everything + the installer

```powershell
pwsh -File installer\build.ps1
```

This builds the host, builds and signs the driver, builds the release app, stages everything and writes
`installer\Output\Tabula-Setup-<version>.exe`. The version is set in two places: `host\CMakeLists.txt`
(`project(tabula VERSION x.y.z)`, used by the program, its file version info and the installer) and
`android\app\build.gradle` (`versionName`, plus a higher `versionCode`). `build.ps1` stops if they differ: the
host updates the app on devices whenever its version differs.

## Building the parts separately (development)

**Host**: `host\build.bat` builds `host\build\tabula.exe`. Run it from a terminal with `--console` to see the log.

**Driver**: `driver\build.bat` compiles, generates the catalog and signs into `driver\out`. Install or update it on
your own PC (UAC) and remove it again with:

```powershell
pwsh -File driver\install.ps1
```

```powershell
pwsh -File driver\uninstall.ps1 -RemoveCertificate
```

**Android app**:

```powershell
cd android
.\gradlew assembleRelease
adb install -r app\build\outputs\apk\release\app-release.apk
```

Set `JAVA_HOME` to Android Studio's `jbr` folder first if `java` isn't on your PATH.

**Icons**: `python tools\make_icons.py` regenerates the Android adaptive icon, `host\res\tabula.ico` and
`docs\icon.png` from one design.

## Developer options

Command-line options of `tabula.exe` (they override the tray settings for that run):

| Option | |
|---|---|
| `--console` / `--no-tray` | Log to a console / run without the tray icon |
| `--list` | List the monitors and exit |
| `--display N` / `--no-virtual` | Stream an existing monitor instead of creating the virtual one |
| `--transport auto\|usb\|adb`, `--serial S`, `--no-adb` | Connection mode, which adb device, skip adb entirely |
| `--encoder auto\|nvenc\|mf`, `--hevc`, `--h264` | Encoder backend and codec |
| `--fps N`, `--bitrate KBPS`, `--size WxH`, `--vbv N` | Refresh rate, bitrate, encode size, max frame size (in average frames) |
| `--pen-test`, `--pen-monitor SECONDS` | Inject a test stroke / log the pen events Windows delivers |

Environment variables for measurements and debugging:

| Variable | |
|---|---|
| `TD_STATS=1` | Performance stats every 2 s instead of every 30 s |
| `TD_MOTION_TEST=<s>` | Scroll dense text on the tablet screen at full rate (repeatable worst case) |
| `TD_INK_TEST=<s>` | Minimal drawing window on the tablet screen; logs pen-to-ink timing |
| `TD_DEBUG=1` | Log every incoming pen sample |
| `TD_SPEED=0..100` | NVENC/MF quality-vs-speed hint |

`host\tools\vmtest.exe W H HZ` plugs the virtual monitor and asks Windows whether it can enable it, without changing
anything. `vmtest.exe log` prints the driver's internal log. Build it with `cl vmtest.cpp setupapi.lib user32.lib`
from a VS developer prompt.
