# Installs the Tabula virtual monitor driver. Asks for admin (UAC) once.
#  1. Trusts our self-signed certificate on this PC (Trusted Root + Trusted Publishers, machine-wide).
#  2. Creates the virtual monitor device and installs the driver on it.
# Secure Boot stays on; no test-signing mode.
# Nothing is shown on screen until the host (tabula.exe) asks the driver to plug the monitor in.
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    Start-Process pwsh -Verb RunAs -ArgumentList '-NoProfile', '-NoExit', '-File', "`"$PSCommandPath`""
    return
}
$out = Join-Path $PSScriptRoot 'out'
Start-Transcript -Path (Join-Path $out 'install.log') -Force | Out-Null
trap { Write-Host "ERROR: $_"; Stop-Transcript | Out-Null; break }
$cer = Join-Path $out 'TabletDisplaySigning.cer'
if (-not (Test-Path $cer)) { throw "Missing $cer - run build.bat and sign.ps1 first." }

Write-Host 'Trusting the Tabula driver signing certificate on this PC...'
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null

Write-Host 'Installing the driver...'
& (Join-Path $out 'tdsetup.exe') install (Join-Path $out 'TabletDisplayDriver.inf')
if ($LASTEXITCODE) { throw 'driver install failed (see above)' }
Get-PnpDevice -FriendlyName 'Tabula Virtual Display', 'Tablet Display Virtual Monitor' -ErrorAction SilentlyContinue | Format-Table Status, FriendlyName, InstanceId
Write-Host 'Done. Start host\build\tabula.exe and plug in the tablet.'
Stop-Transcript | Out-Null
