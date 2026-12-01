# Builds everything and packages installer\Output\Tabula-Setup-<version>.exe.
#   pwsh -File installer\build.ps1
# Needs: VS 2019 Build Tools, the WDK NuGet packages (see README), the driver signing key in your certificate
# store, Android Studio's JDK, the Android SDK (platform-tools) and Inno Setup.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
# The version comes from host\CMakeLists.txt (project(tabula VERSION x.y.z)); the Android app has its own in
# android\app\build.gradle (versionName, versionCode), which must match it.
$version = [regex]::Match((Get-Content "$root\host\CMakeLists.txt" -Raw), 'project\(tabula VERSION ([0-9.]+)').Groups[1].Value
if (-not $version) { throw 'version not found in host\CMakeLists.txt' }
$gradle = Get-Content "$root\android\app\build.gradle" -Raw
if ($gradle -notmatch "versionName = '$([regex]::Escape($version))'") { throw "android\app\build.gradle versionName isn't $version" }

function Step($text) { Write-Host "`n== $text" -ForegroundColor Cyan }

Step 'Windows host'
& cmd /c "`"$root\host\build.bat`""
if ($LASTEXITCODE) { throw 'host build failed' }

Step 'Driver (build + sign)'
# Windows PowerShell (used by the signing step) can't load its certificate provider with PowerShell 7's module path.
$savedModulePath = $env:PSModulePath
$env:PSModulePath = $null
try { & cmd /c "`"$root\driver\build.bat`"" } finally { $env:PSModulePath = $savedModulePath }
if ($LASTEXITCODE) { throw 'driver build failed' }

Step 'Android app (release)'
# Use JAVA_HOME if set, otherwise the JDK that ships with Android Studio.
if (-not ($env:JAVA_HOME -and (Test-Path "$env:JAVA_HOME\bin\java.exe"))) {
    $jbr = Get-ChildItem 'C:\Program Files\Android\Android Studio*\jbr' -Directory -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if (-not $jbr) { throw 'No JDK found: set JAVA_HOME, or install Android Studio' }
    $env:JAVA_HOME = $jbr.FullName
}
Push-Location "$root\android"
try { & .\gradlew.bat assembleRelease --offline -q } finally { Pop-Location }
if ($LASTEXITCODE) { throw 'android build failed' }

Step 'Staging files'
$stage = "$PSScriptRoot\stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory "$stage\driver" | Out-Null
$pt = "$env:LOCALAPPDATA\Android\Sdk\platform-tools"
Copy-Item "$root\host\build\tabula.exe" $stage
Copy-Item "$pt\adb.exe", "$pt\AdbWinApi.dll", "$pt\AdbWinUsbApi.dll" $stage
Copy-Item "$pt\NOTICE.txt" "$stage\adb-NOTICE.txt"
Copy-Item "$root\android\app\build\outputs\apk\release\app-release.apk" "$stage\Tabula.apk"
$out = "$root\driver\out"
Copy-Item "$out\TabletDisplayDriver.dll", "$out\TabletDisplayDriver.inf", "$out\tabletdisplaydriver.cat",
          "$out\TabletDisplaySigning.cer", "$out\tdsetup.exe" "$stage\driver"
Copy-Item "$root\README.md", "$root\LICENSE" $stage

Step 'Installer'
$cert = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new("$out\TabletDisplaySigning.cer")
$iscc = "$env:LOCALAPPDATA\Programs\Inno Setup 7\ISCC.exe"
if (-not (Test-Path $iscc)) { $iscc = 'ISCC.exe' }
& $iscc /Q "/DAppVersion=$version" "/DCertThumb=$($cert.Thumbprint)" "$PSScriptRoot\tabula.iss"
if ($LASTEXITCODE) { throw 'Inno Setup failed' }
$setup = Get-Item "$PSScriptRoot\Output\Tabula-Setup-$version.exe"
Write-Host ("`nBuilt {0} ({1:N1} MB)" -f $setup.FullName, ($setup.Length / 1MB)) -ForegroundColor Green
