# Removes the virtual monitor device and driver package. Asks for admin (UAC).
# Pass -RemoveCertificate to also stop trusting the self-signed certificate on this PC.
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
& (Join-Path $out 'tdsetup.exe') remove

# Delete our package(s) from the driver store.
$drivers = Get-WindowsDriver -Online | Where-Object { $_.OriginalFileName -like '*tabletdisplaydriver.inf' }
foreach ($d in $drivers) {
    Write-Host "Removing $($d.Driver) from the driver store"
    pnputil /delete-driver $d.Driver /uninstall /force | Out-Null
}

if ($RemoveCertificate) {
    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq 'CN=Tablet Display Driver Signing' |
            ForEach-Object { Write-Host "Removing certificate from LocalMachine\$store"; Remove-Item $_.PSPath }
    }
}
Write-Host 'Done.'
