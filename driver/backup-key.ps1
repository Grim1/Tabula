# Saves the driver signing key (certificate + private key) to a password-protected .pfx file.
# Usage:  pwsh -File driver\backup-key.ps1            (saves to your Desktop)
#         pwsh -File driver\backup-key.ps1 -Path E:\TabletDisplaySigning.pfx
param([string]$Path = (Join-Path ([Environment]::GetFolderPath('Desktop')) 'TabletDisplaySigning.pfx'))

$ErrorActionPreference = 'Stop'
$cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object Subject -eq 'CN=Tablet Display Driver Signing' | Select-Object -First 1
if (-not $cert) { throw 'Signing certificate not found in Cert:\CurrentUser\My.' }

Write-Host 'Choose a password for the backup file. You need it to restore the key, so keep it somewhere safe too.'
$pw1 = Read-Host -AsSecureString 'Password'
$pw2 = Read-Host -AsSecureString 'Repeat password'
if ([Net.NetworkCredential]::new('', $pw1).Password -ne [Net.NetworkCredential]::new('', $pw2).Password) {
    throw 'Passwords do not match.'
}
if ([Net.NetworkCredential]::new('', $pw1).Password.Length -lt 8) { throw 'Use at least 8 characters.' }

Export-PfxCertificate -Cert $cert -FilePath $Path -Password $pw1 | Out-Null
Write-Host ""
Write-Host "Saved: $Path"
Write-Host 'Copy it to a USB stick / password manager / cloud vault, then delete the copy on the Desktop.'
Write-Host 'To restore later: double-click the .pfx and import it into "Current User", or run'
Write-Host "  Import-PfxCertificate -FilePath <file> -CertStoreLocation Cert:\CurrentUser\My -Password (Read-Host -AsSecureString)"
