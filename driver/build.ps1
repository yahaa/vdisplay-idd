param(
    [ValidateSet("x64", "arm64")]
    [string]$Arch = "x64",
    [string]$OutDir = "",
    [string]$Version = "0.1.0",
    [int]$BuildNumber = 0,
    [switch]$TestSign
)

$ErrorActionPreference = "Stop"

$DriverDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot  = Split-Path -Parent $DriverDir
$CtlDir    = Join-Path $RepoRoot "ctl"

if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $RepoRoot "dist\vdisplay-idd-$Arch"
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = (Resolve-Path $OutDir).Path

$StageDir = Join-Path ([System.IO.Path]::GetTempPath()) ("vdisplay-idd-stage-" + $Arch + "-" + [Guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Force -Path $StageDir | Out-Null

function Find-VsDevCmd {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) {
        $path = & $vswhere -latest -products * -property installationPath
        if ($path) {
            $cmd = Join-Path $path "Common7\Tools\VsDevCmd.bat"
            if (Test-Path $cmd) { return $cmd }
        }
    }
    foreach ($year in @("2026", "2022", "2019")) {
        foreach ($ed in @("Enterprise", "Professional", "Community", "BuildTools")) {
            foreach ($pf in @("C:\Program Files", "C:\Program Files (x86)")) {
                $cmd = "$pf\Microsoft Visual Studio\$year\$ed\Common7\Tools\VsDevCmd.bat"
                if (Test-Path $cmd) { return $cmd }
            }
        }
    }
    throw "Visual Studio / Build Tools (VsDevCmd.bat) not found."
}

function Find-WdkRoot {
    try {
        $regRoot = (Get-ItemProperty -Path "HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots" -Name "KitsRoot10" -ErrorAction Stop).KitsRoot10
        if ($regRoot -and (Test-Path $regRoot)) {
            return $regRoot.TrimEnd('\')
        }
    } catch {}

    foreach ($candidate in @(
        "C:\Program Files (x86)\Windows Kits\10",
        "C:\Program Files\Windows Kits\10"
    )) {
        if (Test-Path $candidate) {
            return $candidate
        }
    }
    return $null
}

try {
    $wdkRoot = Find-WdkRoot
    if (-not $wdkRoot) {
        throw "Windows Kits 10 root not found."
    }

    $wdkVerObj = Get-ChildItem (Join-Path $wdkRoot "Include") -Directory -ErrorAction SilentlyContinue |
        Where-Object {
            $_.Name -match '^\d+\.\d+\.\d+\.\d+$' -and
            (Test-Path (Join-Path $_.FullName "um\Windows.h")) -and
            (Test-Path (Join-Path $_.FullName "um\iddcx"))
        } |
        Sort-Object { [version]$_.Name } -Descending |
        Select-Object -First 1

    if (-not $wdkVerObj) {
        throw "Matching Windows SDK + WDK IddCx headers not found under $wdkRoot\Include\*\um\iddcx."
    }
    $wdkVer = $wdkVerObj.Name

    $ucrtVerObj = Get-ChildItem (Join-Path $wdkRoot "Include") -Directory -ErrorAction SilentlyContinue |
        Where-Object {
            $_.Name -match '^\d+\.\d+\.\d+\.\d+$' -and
            (Test-Path (Join-Path $_.FullName "ucrt"))
        } |
        Sort-Object { [version]$_.Name } -Descending |
        Select-Object -First 1
    $ucrtVer = if ($ucrtVerObj) { $ucrtVerObj.Name } else { $wdkVer }

    # Locate UMDF headers + matching WdfDriverStubUm.lib across both versioned and unversioned WDK layouts.
    $umdfIncRoots = @(
        (Join-Path $wdkRoot "Include\$wdkVer\wdf\umdf"),
        (Join-Path $wdkRoot "Include\wdf\umdf")
    ) | Where-Object { Test-Path $_ }

    if ($umdfIncRoots.Count -eq 0) {
        throw "UMDF headers not found under $wdkRoot\Include (checked versioned and unversioned layouts)."
    }

    $umdfCandidates = @()
    foreach ($root in $umdfIncRoots) {
        foreach ($d in (Get-ChildItem $root -Directory)) {
            $libHit = @(
                (Join-Path $wdkRoot "Lib\$wdkVer\wdf\umdf\$Arch\$($d.Name)"),
                (Join-Path $wdkRoot "Lib\wdf\umdf\$Arch\$($d.Name)")
            ) | Where-Object { Test-Path (Join-Path $_ "WdfDriverStubUm.lib") } | Select-Object -First 1

            if (-not $libHit) {
                $stub = Get-ChildItem (Join-Path $wdkRoot "Lib") -Recurse -Filter "WdfDriverStubUm.lib" -ErrorAction SilentlyContinue |
                    Where-Object { $_.FullName -match "\\$Arch\\" -and $_.Directory.Name -eq $d.Name } |
                    Select-Object -First 1
                if ($stub) { $libHit = $stub.DirectoryName }
            }

            if ($libHit) {
                $umdfCandidates += [PSCustomObject]@{
                    Ver = $d.Name
                    Inc = $d.FullName
                    Lib = $libHit
                }
            }
        }
    }

    if ($umdfCandidates.Count -eq 0) {
        throw "No matching UMDF headers + WdfDriverStubUm.lib found for Arch=$Arch under $wdkRoot."
    }

    # Prefer UMDF 2.25 for wide Windows 10/11 compatibility, then 2.31, else newest available.
    $umdfSel = $umdfCandidates | Where-Object { $_.Ver -eq "2.25" } | Select-Object -First 1
    if (-not $umdfSel) { $umdfSel = $umdfCandidates | Where-Object { $_.Ver -eq "2.31" } | Select-Object -First 1 }
    if (-not $umdfSel) { $umdfSel = $umdfCandidates | Sort-Object { [version]($_.Ver + ".0") } -Descending | Select-Object -First 1 }

    $umdfVer   = $umdfSel.Ver
    $incUmdf   = $umdfSel.Inc
    $libUmdf   = $umdfSel.Lib
    $umdfMajor = ($umdfVer -split '\.')[0]
    $umdfMinor = ($umdfVer -split '\.')[1]

    # Locate IddCx headers + matching IddCxStub.lib (prefer 1.4 for Win10 1903+ / Win11 compatibility).
    $iddcxDirs = Get-ChildItem (Join-Path $wdkRoot "Include\$wdkVer\um\iddcx") -Directory | Sort-Object Name
    $iddcxCandidates = @()
    foreach ($d in $iddcxDirs) {
        $libHit = Join-Path $wdkRoot "Lib\$wdkVer\um\$Arch\iddcx\$($d.Name)"
        if (-not (Test-Path (Join-Path $libHit "IddCxStub.lib"))) {
            $stub = Get-ChildItem (Join-Path $wdkRoot "Lib") -Recurse -Filter "IddCxStub.lib" -ErrorAction SilentlyContinue |
                Where-Object { $_.FullName -match "\\$Arch\\" -and $_.Directory.Name -eq $d.Name } |
                Select-Object -First 1
            if ($stub) { $libHit = $stub.DirectoryName } else { $libHit = $null }
        }
        if ($libHit) {
            $iddcxCandidates += [PSCustomObject]@{
                Ver = $d.Name
                Inc = $d.FullName
                Lib = $libHit
            }
        }
    }
    if ($iddcxCandidates.Count -eq 0) {
        throw "No matching IddCx headers + IddCxStub.lib found for Arch=$Arch under $wdkRoot."
    }

    $iddcxSel = $iddcxCandidates | Where-Object { $_.Ver -eq "1.4" } | Select-Object -First 1
    if (-not $iddcxSel) { $iddcxSel = $iddcxCandidates | Select-Object -First 1 }

    $iddcxVer   = $iddcxSel.Ver
    $incIddcx   = $iddcxSel.Inc
    $libIddcx   = $iddcxSel.Lib
    $iddcxMajor = ($iddcxVer -split '\.')[0]
    $iddcxMinor = ($iddcxVer -split '\.')[1]

    $incUm     = Join-Path $wdkRoot "Include\$wdkVer\um"
    $incShared = Join-Path $wdkRoot "Include\$wdkVer\shared"
    $incUcrt   = Join-Path $wdkRoot "Include\$ucrtVer\ucrt"
    $libUm     = Join-Path $wdkRoot "Lib\$wdkVer\um\$Arch"
    $libUcrt   = Join-Path $wdkRoot "Lib\$ucrtVer\ucrt\$Arch"
    $sdkBinX64 = Join-Path $wdkRoot "bin\$wdkVer\x64"

    # Compute deterministic 4-part version and DriverVer date.
    $cleanVer = $Version -replace '^v', ''
    $parts = $cleanVer -split '\.'
    $vMaj = if ($parts.Count -ge 1 -and $parts[0] -match '^\d+$') { [int]$parts[0] } else { 0 }
    $vMin = if ($parts.Count -ge 2 -and $parts[1] -match '^\d+$') { [int]$parts[1] } else { 1 }
    $vPat = if ($parts.Count -ge 3 -and $parts[2] -match '^\d+$') { [int]$parts[2] } else { 0 }
    if ($BuildNumber -lt 0 -or $BuildNumber -gt 65535) {
        throw "BuildNumber must be in 0..65535 (got $BuildNumber)."
    }
    $verComma   = "$vMaj,$vMin,$vPat,$BuildNumber"
    $verStr     = "$vMaj.$vMin.$vPat.$BuildNumber"
    $driverDate = [DateTime]::UtcNow.ToString("MM/dd/yyyy", [Globalization.CultureInfo]::InvariantCulture)

    Write-Host "Using WDK=$wdkVer UCRT=$ucrtVer UMDF=$umdfVer IddCx=$iddcxVer Arch=$Arch Version=$verStr"

    # Generate version header consumed by rc.exe for both VDisplayIdd.dll and iddctl.exe.
    $verHeaderDir = Join-Path $StageDir "gen"
    New-Item -ItemType Directory -Force -Path $verHeaderDir | Out-Null
    $verHeader = @"
#pragma once
#define VDISPLAY_VER_COMMA $verComma
#define VDISPLAY_VER_STR   "$verStr"
"@
    Set-Content -Path (Join-Path $verHeaderDir "version_gen.h") -Value $verHeader -Encoding ASCII

    $driverStage = Join-Path $StageDir "driver"
    New-Item -ItemType Directory -Force -Path $driverStage | Out-Null

    $vsDevCmd = Find-VsDevCmd
    $vsArch   = if ($Arch -eq "arm64") { "arm64" } else { "amd64" }

    $dllPath   = Join-Path $driverStage "VDisplayIdd.dll"
    $drvObj    = Join-Path $StageDir "Driver.obj"
    $drvRes    = Join-Path $StageDir "VDisplayIdd.res"
    $drvSrc    = Join-Path $DriverDir "Driver.cpp"
    $drvRc     = Join-Path $DriverDir "VDisplayIdd.rc"

    $ctlExe    = Join-Path $OutDir "iddctl.exe"
    $ctlObj    = Join-Path $StageDir "iddctl.obj"
    $ctlRes    = Join-Path $StageDir "iddctl.res"
    $ctlSrc    = Join-Path $CtlDir "main.cpp"
    $ctlRc     = Join-Path $CtlDir "iddctl.rc"

    $cmdFile = Join-Path $StageDir "build_all.cmd"
    $cmdBody = @"
@echo off
call "$vsDevCmd" -arch=$vsArch -host_arch=amd64 || exit /b 1
set "PATH=$sdkBinX64;%PATH%"

rc.exe /nologo /DVDISPLAY_USE_GEN_VERSION /I"$verHeaderDir" /I"$incUm" /I"$incShared" /fo"$drvRes" "$drvRc" || exit /b 1
cl.exe /nologo /c /EHsc /MT /O2 /W4 /std:c++17 ^
  /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x0A00 ^
  /DUMDF_VERSION_MAJOR=$umdfMajor /DUMDF_VERSION_MINOR=$umdfMinor ^
  /DIDDCX_VERSION_MAJOR=$iddcxMajor /DIDDCX_VERSION_MINOR=$iddcxMinor ^
  /I"$DriverDir" /I"$incUmdf" /I"$incIddcx" /I"$incUm" /I"$incShared" /I"$incUcrt" ^
  /Fo"$drvObj" "$drvSrc" || exit /b 1
link.exe /nologo /DLL /MANIFEST:NO /SUBSYSTEM:WINDOWS,10.0 /OUT:"$dllPath" ^
  /LIBPATH:"$libUmdf" /LIBPATH:"$libIddcx" /LIBPATH:"$libUm" /LIBPATH:"$libUcrt" ^
  "$drvObj" "$drvRes" WdfDriverStubUm.lib IddCxStub.lib dxgi.lib d3d11.lib avrt.lib ole32.lib uuid.lib user32.lib advapi32.lib ntdll.lib mincore.lib || exit /b 1

rc.exe /nologo /DVDISPLAY_USE_GEN_VERSION /I"$verHeaderDir" /I"$incUm" /I"$incShared" /fo"$ctlRes" "$ctlRc" || exit /b 1
cl.exe /nologo /c /EHsc /MT /O2 /W4 /std:c++17 ^
  /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS /D_WIN32_WINNT=0x0A00 ^
  /I"$DriverDir" /I"$incUm" /I"$incShared" /I"$incUcrt" ^
  /Fo"$ctlObj" "$ctlSrc" || exit /b 1
link.exe /nologo /SUBSYSTEM:CONSOLE,10.0 /OUT:"$ctlExe" ^
  /LIBPATH:"$libUm" /LIBPATH:"$libUcrt" ^
  "$ctlObj" "$ctlRes" cfgmgr32.lib setupapi.lib newdev.lib user32.lib advapi32.lib || exit /b 1
"@
    Set-Content -Path $cmdFile -Value $cmdBody -Encoding ASCII

    cmd.exe /c "`"$cmdFile`""
    if ($LASTEXITCODE -ne 0) {
        throw "Compilation failed with exit code $LASTEXITCODE"
    }

    # Stamp architecture, UMDF library version, and DriverVer into driver\VDisplayIdd.inf.
    $infArch = if ($Arch -eq "arm64") { "NTARM64" } else { "NTamd64" }
    $infDest = Join-Path $driverStage "VDisplayIdd.inf"
    $infRaw  = Get-Content (Join-Path $DriverDir "VDisplayIdd.inf") -Raw
    $infRaw  = $infRaw -replace '\$ARCH\$', $infArch
    $infRaw  = $infRaw -replace 'UmdfLibraryVersion=.*', "UmdfLibraryVersion=$umdfVer.0"
    $infRaw  = $infRaw -replace 'DriverVer=.*', "DriverVer=$driverDate,$verStr"
    Set-Content -Path $infDest -Value $infRaw -NoNewline -Encoding ASCII

    # Generate catalog file in isolated driver stage directory (contains ONLY VDisplayIdd.dll and VDisplayIdd.inf).
    $inf2cat = Get-ChildItem (Join-Path $wdkRoot "bin") -Recurse -Filter "Inf2Cat.exe" -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending |
        Select-Object -First 1
    if (-not $inf2cat) {
        throw "Inf2Cat.exe not found under $wdkRoot\bin."
    }

    $catOs = if ($Arch -eq "arm64") { "10_VB_ARM64" } else { "10_X64" }
    & $inf2cat.FullName "/driver:$driverStage" "/os:$catOs" "/uselocaltime"
    if ($LASTEXITCODE -ne 0) {
        throw "Inf2Cat.exe failed with exit code $LASTEXITCODE"
    }

    $catStage = Join-Path $driverStage "VDisplayIdd.cat"
    if (-not (Test-Path $catStage)) {
        throw "Expected catalog file was not produced: $catStage"
    }

    # Assemble clean flat release package in $OutDir.
    Copy-Item -Force $dllPath  (Join-Path $OutDir "VDisplayIdd.dll")
    Copy-Item -Force $infDest  (Join-Path $OutDir "VDisplayIdd.inf")
    Copy-Item -Force $catStage (Join-Path $OutDir "VDisplayIdd.cat")
    Copy-Item -Force (Join-Path $RepoRoot "LICENSE")   (Join-Path $OutDir "LICENSE")
    Copy-Item -Force (Join-Path $RepoRoot "README.md") (Join-Path $OutDir "README.md")

    if ($TestSign) {
        $signtool = Get-ChildItem (Join-Path $wdkRoot "bin") -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\' } |
            Sort-Object FullName -Descending |
            Select-Object -First 1
        if (-not $signtool) {
            throw "signtool.exe not found under $wdkRoot\bin."
        }

        $certSubject = "CN=vdisplay-idd Virtual Display Test"
        $cert = Get-ChildItem Cert:\CurrentUser\My | Where-Object { $_.Subject -eq $certSubject } | Select-Object -First 1
        if (-not $cert) {
            $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $certSubject -CertStoreLocation Cert:\CurrentUser\My -HashAlgorithm SHA256 -KeyLength 2048
        }
        $cerPath = Join-Path $OutDir "VDisplayIddTest.cer"
        Export-Certificate -Cert $cert -FilePath $cerPath -Force | Out-Null

        foreach ($target in @("VDisplayIdd.dll", "VDisplayIdd.cat", "iddctl.exe")) {
            $filePath = Join-Path $OutDir $target
            & $signtool.FullName sign /v /s My /n "vdisplay-idd Virtual Display Test" /fd SHA256 $filePath
            if ($LASTEXITCODE -ne 0) {
                throw "signtool failed for $target"
            }
        }
        Write-Host "Test-signed package ready in $OutDir (cert: $cerPath)"
    } else {
        Write-Host "Built unsigned package in $OutDir"
    }
} finally {
    Remove-Item -Recurse -Force -ErrorAction SilentlyContinue $StageDir
}
