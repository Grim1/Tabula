@echo off
rem Builds and signs the driver package in driver\out: TabletDisplayDriver.dll (IddCx 1.4 / UMDF 2.31
rem user-mode driver), .inf, .cat, plus tdsetup.exe.
rem Needs: VS C++ build tools, and the WDK + SDK NuGet packages extracted to %LOCALAPPDATA%\tabletdisplay-wdk
rem (see README: "Driver toolchain").
setlocal
set W=%LOCALAPPDATA%\tabletdisplay-wdk
set WDK=%W%\microsoft.windows.wdk.x64\c
set SDK=%W%\microsoft.windows.sdk.cpp\c
set SDK64=%W%\microsoft.windows.sdk.cpp.x64\c
set V=10.0.26100.0
if not exist "%WDK%\Include\%V%\um\iddcx\1.4\IddCx.h" (echo WDK packages not found in %W% & exit /b 1)

for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

rem Use only the WDK/SDK 26100 headers and libs (not whatever SDK vcvars picked).
set INCLUDE=%WDK%\Include\%V%\um\iddcx\1.4;%WDK%\Include\wdf\umdf\2.31;%WDK%\Include\%V%\um;%WDK%\Include\%V%\shared;%SDK%\Include\%V%\um;%SDK%\Include\%V%\shared;%SDK%\Include\%V%\ucrt;%SDK%\Include\%V%\winrt;%VCToolsInstallDir%include
set LIB=%WDK%\Lib\wdf\umdf\x64\2.31;%WDK%\Lib\%V%\um\x64\iddcx\1.4;%WDK%\Lib\%V%\um\x64;%SDK64%\um\x64;%SDK64%\ucrt\x64;%VCToolsInstallDir%lib\x64

cd /d "%~dp0"
if not exist out mkdir out
cl /nologo /c /O2 /MT /EHsc /std:c++17 /W3 /Zi /utf-8 ^
   /DUNICODE /D_UNICODE /D_WINDLL /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 ^
   /DUMDF_VERSION_MAJOR=2 /DUMDF_VERSION_MINOR=31 ^
   /DIDDCX_VERSION_MAJOR=1 /DIDDCX_VERSION_MINOR=4 /DIDDCX_MINIMUM_VERSION_REQUIRED=4 ^
   /Fo:out\Driver.obj /Fd:out\ src\Driver.cpp || exit /b 1
link /nologo /DLL /DEBUG /OPT:REF /OPT:ICF /OUT:out\TabletDisplayDriver.dll /PDB:out\TabletDisplayDriver.pdb ^
   out\Driver.obj WdfDriverStubUm.lib iddcxstub.lib OneCoreUAP.lib avrt.lib d3d11.lib dxgi.lib ntdll.lib || exit /b 1

rem Installer helper (creates the root device).
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /utf-8 /DUNICODE /D_UNICODE /Fo:out\tdsetup.obj /Fe:out\tdsetup.exe ^
   src\tdsetup.cpp setupapi.lib newdev.lib OneCoreUAP.lib || exit /b 1

rem Driver package: INF (with today's DriverVer) + DLL + catalog.
for /f %%d in ('powershell -NoProfile -Command "Get-Date -Format MM/dd/yyyy"') do set TODAY=%%d
powershell -NoProfile -Command "(Get-Content TabletDisplayDriver.inf) -replace '^DriverVer.*', 'DriverVer = %TODAY%,1.0.0.%RANDOM%' | Set-Content out\TabletDisplayDriver.inf -Encoding ascii" || exit /b 1
del /q out\TabletDisplayDriver.cat 2>nul
"%WDK%\bin\%V%\x86\Inf2Cat.exe" /driver:"%~dp0out" /os:10_X64 /uselocaltime >out\inf2cat.log || (type out\inf2cat.log & exit /b 1)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0sign.ps1" || exit /b 1
echo Built and signed %~dp0out  (install with install.ps1)
