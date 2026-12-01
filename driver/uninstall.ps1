# Removes the virtual monitor device and driver package (development setup; the installer has its own uninstall).
# Asks for admin (UAC). Pass -RemoveCertificate to also stop trusting the self-signed certificate on this PC.
param([switch]$RemoveCertificate)
$ErrorActionPreference = 'Stop'
if (-not ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator)) {
    $a = @('-NoProfile', '-NoExit', '-File', "`"$PSCommandPath`"")
    if ($RemoveCertificate) { $a += '-RemoveCertificate' }
    Start-Process pwsh -Verb RunAs -ArgumentList $a
    return
}
$out = Join-Path $PSScriptRoot 'out'
# Removes the device and deletes our package(s) from the driver store.
& (Join-Path $out 'tdsetup.exe') remove

if ($RemoveCertificate) {
    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq 'CN=Tablet Display Driver Signing' |
            ForEach-Object { Write-Host "Removing certificate from LocalMachine\$store"; Remove-Item $_.PSPath }
    }
}
Write-Host 'Done.'
