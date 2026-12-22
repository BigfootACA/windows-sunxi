# SPDX-License-Identifier: GPL-2.0-or-later
[CmdletBinding()]
param (
    [Parameter(Mandatory)][string]$PackageDir,
    [string]$WdkVersion = '10.0.28000.0',
    [string]$WdkBin,
    [string]$CertificateThumbprint
)

$ErrorActionPreference = 'Stop'
$package = (Resolve-Path -LiteralPath $PackageDir).Path
if (!$WdkBin) {
    $kitsRoot = Join-Path ${env:ProgramFiles(x86)} 'Windows Kits\10'
    if ($env:WindowsSdkDir) {
        $kitsRoot = $env:WindowsSdkDir
    }
    $WdkBin = Join-Path $kitsRoot "bin\$WdkVersion"
}

$signTool = Join-Path $WdkBin 'x64\signtool.exe'
$inf2Cat = Join-Path $WdkBin 'x86\Inf2Cat.exe'
foreach ($tool in @($signTool, $inf2Cat)) {
    if (!(Test-Path -LiteralPath $tool -PathType Leaf)) {
        throw "WDK tool not found at '$tool'. Specify -WdkBin for an alternate WDK or EWDK."
    }
}

$infs = @(Get-ChildItem -LiteralPath $package -File -Filter '*.inf')
$drivers = @(Get-ChildItem -LiteralPath $package -File -Filter '*.sys' -Recurse)
if (!$infs -or !$drivers) {
    throw "Expected a staged driver package with an INF and a SYS in '$package'."
}
if (Get-ChildItem -LiteralPath $package -File -Filter '*.cat' -Recurse) {
    throw "A catalog already exists in '$package'. Stage a fresh unsigned package before signing."
}

$certificatePath = Join-Path $package 'sunxi-test-signing.cer'
if (Test-Path -LiteralPath $certificatePath) {
    throw "A certificate already exists at '$certificatePath'. Stage a fresh package before signing."
}

$createdCertificate = !$CertificateThumbprint
try {
    if ($createdCertificate) {
        $certificateOptions = @{
            Type = 'CodeSigningCert'
            Subject = 'CN=windows-sunxi development driver'
            CertStoreLocation = 'Cert:\CurrentUser\My'
            KeyAlgorithm = 'RSA'
            KeyLength = 2048
            KeyExportPolicy = 'NonExportable'
            HashAlgorithm = 'SHA256'
            NotAfter = (Get-Date).AddYears(1)
        }
        $certificate = New-SelfSignedCertificate @certificateOptions
    } else {
        if ($CertificateThumbprint -notmatch '^[0-9a-fA-F]{40}$') {
            throw 'Expected a 40-digit certificate thumbprint.'
        }
        $certificate = Get-Item -LiteralPath "Cert:\CurrentUser\My\$CertificateThumbprint"
        if (!$certificate.HasPrivateKey) {
            throw 'The supplied certificate has no private key.'
        }
    }

    $signArguments = @('sign', '/fd', 'SHA256', '/s', 'My', '/sha1', $certificate.Thumbprint)
    foreach ($driver in $drivers) {
        & $signTool @signArguments $driver.FullName | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "SignTool failed for '$($driver.FullName)' with exit code $LASTEXITCODE."
        }
    }

    & $inf2Cat "/driver:$package" '/os:10_GE_ARM64' '/uselocaltime' | Out-Host
    if ($LASTEXITCODE -ne 0) {
        throw "Inf2Cat failed with exit code $LASTEXITCODE."
    }

    $catalogs = @(Get-ChildItem -LiteralPath $package -File -Filter '*.cat' -Recurse)
    if (!$catalogs) {
        throw 'Inf2Cat completed without producing a catalog. Check the INF CatalogFile directives.'
    }
    Add-Type -AssemblyName System.Security
    foreach ($catalog in $catalogs) {
        & $signTool @signArguments $catalog.FullName | Out-Host
        if ($LASTEXITCODE -ne 0) {
            throw "SignTool failed for '$($catalog.FullName)' with exit code $LASTEXITCODE."
        }
        $signedCatalog = New-Object System.Security.Cryptography.Pkcs.SignedCms
        $signedCatalog.Decode([IO.File]::ReadAllBytes($catalog.FullName))
        $signedCatalog.CheckSignature($true)
        if ($signedCatalog.SignerInfos[0].Certificate.Thumbprint -ne $certificate.Thumbprint) {
            throw "Unexpected signer on '$($catalog.FullName)'."
        }
    }
    Export-Certificate -Cert $certificate -FilePath $certificatePath | Out-Null
    Write-Host "Test-signed ARM64 package at $package ($($certificate.Thumbprint))."
} finally {
    if ($createdCertificate -and $certificate) {
        Remove-Item -LiteralPath "Cert:\CurrentUser\My\$($certificate.Thumbprint)" -DeleteKey
    }
}
