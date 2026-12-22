# SPDX-License-Identifier: GPL-2.0-or-later
# Assemble, test-sign, Inf2Cat, and verify all driver packages plus KDNET/tools.
[CmdletBinding()]
param(
    [string]$OsMask = '10_GE_ARM64',
    [string]$CertSubject = 'CN=windows-sunxi Test',
    [string]$DefaultPfxPassword = 'sunxi-test',
    [string]$MesaIncluded = 'true'
)

$ErrorActionPreference = 'Stop'
$mesaOn = ($MesaIncluded -notin @('false', 'False', '0', ''))
Add-Type -AssemblyName System.Security

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
Push-Location $repo

try {
    $kitbin = (Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin\10.*' -Directory |
        Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1).FullName
    $signtool = Join-Path $kitbin 'x64\signtool.exe'
    $inf2cat  = Join-Path $kitbin 'x86\Inf2Cat.exe'
    $stampinf = Join-Path $kitbin 'x86\stampinf.exe'
    foreach ($tool in @($signtool, $inf2cat, $stampinf)) {
        if (-not (Test-Path $tool)) {
            throw "Missing WDK tool: $tool"
        }
    }

    New-Item -ItemType Directory -Force out\release\drivers, out\release\tools, out\release\licenses | Out-Null
    $tempRoot = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }
    $pfx = Join-Path $tempRoot 'sunxi_test.pfx'
    $cer = 'out\release\sunxi-test-signing.cer'
    $rootCaSrc = 'tools\certs\ClassFunRootCA.cer'
    $rootCaDst = 'out\release\ClassFunRootCA.cer'
    $pfxPw = if ($env:PFX_PW_SECRET) { $env:PFX_PW_SECRET } else { $DefaultPfxPassword }
    $pw = ConvertTo-SecureString $pfxPw -AsPlainText -Force

    if ($env:PFX_B64) {
        [IO.File]::WriteAllBytes($pfx, [Convert]::FromBase64String($env:PFX_B64))
        $cert = Import-PfxCertificate -FilePath $pfx -CertStoreLocation Cert:\CurrentUser\My -Password $pw -Exportable
        Export-Certificate -Cert $cert -FilePath $cer | Out-Null
        Write-Host "[sign] Using secret SUNXI_PFX_BASE64: $($cert.Subject) ($($cert.Thumbprint))"
        if ($cert.Issuer -ne $cert.Subject -and (Test-Path $rootCaSrc)) {
            Copy-Item $rootCaSrc $rootCaDst -Force
            Write-Host "[sign] Bundled root CA certificate: $rootCaDst"
        }
    } else {
        Write-Host '::warning::SUNXI_PFX_BASE64 not set; generating ephemeral self-signed test certificate.'
        $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $CertSubject `
            -CertStoreLocation Cert:\CurrentUser\My -KeyExportPolicy Exportable `
            -KeyAlgorithm RSA -KeyLength 2048 -HashAlgorithm SHA256 `
            -KeyUsage DigitalSignature -NotBefore (Get-Date).AddDays(-7) -NotAfter (Get-Date).AddYears(10)
        Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pw | Out-Null
        Export-Certificate -Cert $cert -FilePath $cer | Out-Null
    }

    $pool = @{}
    foreach ($dir in @('staging\wdk\arm64', 'staging\wdk\win32', 'staging\wdk\firmware', 'staging\mesa\umd')) {
        if (Test-Path $dir) {
            Get-ChildItem $dir -File | ForEach-Object { $pool[$_.Name.ToLowerInvariant()] = $_.FullName }
        }
    }
    $stampedInfPool = @{}
    if (Test-Path 'staging\wdk\inf') {
        Get-ChildItem 'staging\wdk\inf' -File -Filter '*.inf' | ForEach-Object {
            $stampedInfPool[$_.Name.ToLowerInvariant()] = $_.FullName
        }
    }

    function Parse-SourceDisksFiles([string]$infContent) {
        $files = @()
        $inSec = $false
        foreach ($line in ($infContent -split "\r?\n")) {
            $clean = ($line -split ';', 2)[0].Trim()
            if (-not $clean) { continue }
            if ($clean -match '^\[(.+)\]$') {
                $inSec = ($Matches[1] -match '^SourceDisksFiles')
                continue
            }
            if ($inSec -and $clean -match '^([^=\s]+)\s*=') {
                $files += $Matches[1].Trim()
            }
        }
        return $files
    }

    # Exclude unfinished skeleton drivers (such as aicsemi_aic8800) from the
    # default release bundle so recursive driver injection does not claim vendor hardware.
    $infs = Get-ChildItem 'drivers' -Recurse -File -Filter '*.inf' |
        Where-Object { $_.FullName -notmatch '[\\/]aicsemi_aic8800[\\/]' } |
        Sort-Object FullName
    $failed = @()
    $packaged = 0

    foreach ($srcInf in $infs) {
        $name = [IO.Path]::GetFileNameWithoutExtension($srcInf.Name)
        $dest = Join-Path 'out\release\drivers' $name
        New-Item -ItemType Directory -Force $dest | Out-Null

        $infKey = $srcInf.Name.ToLowerInvariant()
        $chosenInf = if ($stampedInfPool.ContainsKey($infKey)) { $stampedInfPool[$infKey] } else { $srcInf.FullName }
        $destInf = Join-Path $dest $srcInf.Name
        Copy-Item $chosenInf $destInf -Force

        $rawInf = Get-Content $destInf -Raw
        if ($rawInf -match '\$ARCH\$|\$KMDFVERSION\$') {
            & $stampinf -f $destInf -a ARM64 -k 1.33 | Out-Host
            if ($LASTEXITCODE -ne 0) {
                Write-Host "::error::stampinf failed for $name"
                $failed += "$name (stampinf)"
                continue
            }
            $rawInf = Get-Content $destInf -Raw
        }

        $reqFiles = Parse-SourceDisksFiles $rawInf
        $missing = @()
        foreach ($f in $reqFiles) {
            $k = $f.ToLowerInvariant()
            if ($pool.ContainsKey($k)) {
                Copy-Item $pool[$k] (Join-Path $dest $f) -Force
            } else {
                $missing += $f
            }
        }

        if ($missing.Count -gt 0) {
            if ($name -eq 'sunxi_gpu' -and -not $mesaOn) {
                Write-Host '::notice::sunxi_gpu Mesa UMDs omitted (include_mesa_umd=false); signing KMD/D3D12 PEs without Inf2Cat.'
                $peFiles = @(Get-ChildItem $dest -File | Where-Object { $_.Extension.ToLowerInvariant() -in @('.sys', '.dll', '.exe') })
                foreach ($pe in $peFiles) {
                    & $signtool sign /fd SHA256 /ph /f $pfx /p $pfxPw $pe.FullName | Out-Host
                    if ($LASTEXITCODE -ne 0) { $failed += "$name (signtool $($pe.Name))" }
                }
                continue
            }
            Write-Host "::error::$($name): missing files required by $($srcInf.Name): $($missing -join ', ')"
            $failed += "$name (missing: $($missing -join ', '))"
            continue
        }

        $signOk = $true
        $expectedPes = @($reqFiles | Where-Object { $_ -match '\.(sys|dll|exe)$' })
        $peFiles = @(Get-ChildItem $dest -File | Where-Object { $_.Extension.ToLowerInvariant() -in @('.sys', '.dll', '.exe') })
        if ($peFiles.Count -lt $expectedPes.Count) {
            Write-Host "::error::$($name): expected $($expectedPes.Count) PE payloads to sign, found $($peFiles.Count)"
            $failed += "$name (missing PE payloads)"
            continue
        }
        foreach ($pe in $peFiles) {
            & $signtool sign /fd SHA256 /ph /f $pfx /p $pfxPw $pe.FullName | Out-Host
            if ($LASTEXITCODE -ne 0) {
                Write-Host "::error::signtool failed for $name/$($pe.Name)"
                $signOk = $false
                continue
            }
            $peSig = Get-AuthenticodeSignature -FilePath $pe.FullName
            if (-not $peSig.SignerCertificate -or $peSig.SignerCertificate.Thumbprint -ne $cert.Thumbprint) {
                Write-Host "::error::missing or mismatched embedded signature on $name/$($pe.Name) ($($peSig.Status))"
                $signOk = $false
            }
        }
        if (-not $signOk) { $failed += "$name (signtool PE)"; continue }

        & $inf2cat "/driver:$dest" "/os:$OsMask" '/uselocaltime' | Out-Host
        if ($LASTEXITCODE -ne 0) {
            Write-Host "::error::Inf2Cat failed for $name"
            $failed += "$name (Inf2Cat)"
            continue
        }

        $cats = @(Get-ChildItem $dest -File -Filter '*.cat')
        if ($cats.Count -eq 0) {
            Write-Host "::error::$($name): Inf2Cat produced no .cat file"
            $failed += "$name (no cat)"
            continue
        }
        foreach ($cat in $cats) {
            & $signtool sign /fd SHA256 /f $pfx /p $pfxPw $cat.FullName | Out-Host
            if ($LASTEXITCODE -ne 0) {
                $failed += "$name (signtool cat)"
                continue
            }
            $cms = New-Object System.Security.Cryptography.Pkcs.SignedCms
            $cms.Decode([IO.File]::ReadAllBytes($cat.FullName))
            $cms.CheckSignature($true)
            if ($cms.SignerInfos[0].Certificate.Thumbprint -ne $cert.Thumbprint) {
                throw "Unexpected signer thumbprint on $($cat.FullName)"
            }
        }
        $packaged++
        Write-Host "[ok] packaged & signed $name ($($reqFiles.Count) payload files, $($peFiles.Count) PEs signed)"
    }

    foreach ($t in @('sunxi_gpu_probe.exe', 'sunxi_npu_probe.exe')) {
        if ($pool.ContainsKey($t)) {
            Copy-Item $pool[$t] (Join-Path 'out\release\tools' $t) -Force
        }
    }
    if (Test-Path 'staging\mesa\tools') {
        Get-ChildItem 'staging\mesa\tools' -File | ForEach-Object {
            Copy-Item $_.FullName (Join-Path 'out\release\tools' $_.Name) -Force
        }
    }

    Copy-Item 'LICENSE' 'out\release\LICENSE' -Force
    Copy-Item 'THIRD_PARTY_LICENSES.md' 'out\release\THIRD_PARTY_LICENSES.md' -Force
    Copy-Item 'drivers\sunxi_gpu\firmware\LICENSE.powervr' 'out\release\licenses\LICENSE.powervr' -Force
    if (Test-Path 'staging\mesa\licenses') {
        Copy-Item 'staging\mesa\licenses\*' 'out\release\licenses\' -Recurse -Force
    }

    Remove-Item $pfx -Force -ErrorAction SilentlyContinue

    Write-Host "Packaged & signed $packaged / $($infs.Count) driver INF packages."
    if ($failed.Count -gt 0) {
        Write-Host "::error::Packaging/signing failures: $($failed -join '; ')"
        exit 1
    }
} finally {
    Pop-Location
}
