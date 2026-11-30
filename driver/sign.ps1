# Signs the driver package in driver\out with our own self-signed code-signing certificate.
# No admin needed. The certificate (with its private key) lives in your user certificate store:
#   certmgr.msc -> Personal -> Certificates -> "Tablet Display Driver Signing"
# Its public part is written to driver\out\TabletDisplaySigning.cer for install.ps1 to trust.
$ErrorActionPreference = 'Stop'
$subject = 'CN=Tablet Display Driver Signing'
$out = Join-Path $PSScriptRoot 'out'

$cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq $subject -and $_.HasPrivateKey -and $_.NotAfter -gt (Get-Date) } |
    Sort-Object NotAfter -Descending | Select-Object -First 1
if (-not $cert) {
    Write-Host "Creating self-signed code-signing certificate '$subject' (valid 10 years)"
    $cert = New-SelfSignedCertificate -Subject $subject -Type CodeSigningCert -CertStoreLocation Cert:\CurrentUser\My `
        -KeyAlgorithm RSA -KeyLength 3072 -HashAlgorithm SHA256 -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(10)
}
Write-Host "Signing with $($cert.Thumbprint)"
Export-Certificate -Cert $cert -FilePath (Join-Path $out 'TabletDisplaySigning.cer') -Type CERT | Out-Null

$sdkBins = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue | Sort-Object FullName -Descending
if (-not $sdkBins) { throw 'signtool.exe not found (Windows SDK)' }
$signtool = $sdkBins[0].FullName

$wdk = Join-Path $env:LOCALAPPDATA 'tabletdisplay-wdk\microsoft.windows.wdk.x64\c\bin\10.0.26100.0\x86\Inf2Cat.exe'

# 1) sign the DLL, 2) rebuild the catalog so it hashes the signed DLL, 3) sign the catalog.
& $signtool sign /q /fd SHA256 /sha1 $cert.Thumbprint /s My (Join-Path $out 'TabletDisplayDriver.dll')
if ($LASTEXITCODE) { throw 'signing the DLL failed' }
Remove-Item (Join-Path $out '*.cat') -ErrorAction SilentlyContinue
& $wdk /driver:$out /os:10_X64 /uselocaltime | Out-Null
if ($LASTEXITCODE) { throw 'Inf2Cat failed' }
& $signtool sign /q /fd SHA256 /sha1 $cert.Thumbprint /s My (Join-Path $out 'TabletDisplayDriver.cat')
if ($LASTEXITCODE) { throw 'signing the catalog failed' }
Write-Host "Signed driver package in $out"
