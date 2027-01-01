param(
    [string]$Configuration = "Release",
    [string]$Version = "",
    [string]$PlatformTools = "",
    [string]$ApkPath = "",
    [string]$CertPfx = $env:VIRCAM_CERT_PFX,
    [string]$CertPassword = $env:VIRCAM_CERT_PASSWORD,
    [string]$TimestampUrl = $env:VIRCAM_TIMESTAMP_URL,
    [switch]$SkipPcBuild,
    [switch]$SkipAndroidBuild,
    [switch]$NoZip
)

$ErrorActionPreference = "Stop"
$PcDir = Split-Path -Parent $PSScriptRoot
$Root = Split-Path -Parent $PcDir

if (-not $Version) {
    $versionHeader = Join-Path $PcDir "common\version.h"
    $content = Get-Content -Raw -Encoding UTF8 $versionHeader
    if ($content -match 'VIRCAM_VERSION_UTF8\s+"([^"]+)"') {
        $Version = $Matches[1]
    } else {
        throw "Cannot read VIRCAM_VERSION_UTF8 from $versionHeader"
    }
}

function Find-Bash {
    if ($env:VIRCAM_BASH -and (Test-Path $env:VIRCAM_BASH)) { return $env:VIRCAM_BASH }
    $command = Get-Command bash.exe -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }
    $git = Get-Command git.exe -ErrorAction SilentlyContinue
    if ($git) {
        $gitRoot = Split-Path -Parent (Split-Path -Parent $git.Source)
        foreach ($relative in @("bin\bash.exe", "usr\bin\bash.exe")) {
            $candidate = Join-Path $gitRoot $relative
            if (Test-Path $candidate) { return $candidate }
        }
    }
    foreach ($candidate in @("C:\Program Files\Git\bin\bash.exe", "C:\Program Files\Git\usr\bin\bash.exe")) {
        if (Test-Path $candidate) { return $candidate }
    }
    return $null
}

function Find-SignTool {
    if ($env:VIRCAM_SIGNTOOL -and (Test-Path $env:VIRCAM_SIGNTOOL)) { return $env:VIRCAM_SIGNTOOL }
    $command = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($command) { return $command.Source }
    $kits = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10\bin"
    if (Test-Path $kits) {
        $tool = Get-ChildItem $kits -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match '\\x64\\' } |
            Sort-Object FullName -Descending |
            Select-Object -First 1
        if ($tool) { return $tool.FullName }
    }
    return $null
}

Push-Location $Root
try {
    Write-Host "== VirCam packaging $Version =="

    if (-not $SkipPcBuild) {
        Write-Host "[1/5] Building PC side ($Configuration)..."
        & cmd.exe /c "`"$PcDir\tools\build.cmd`" $Configuration"
        if ($LASTEXITCODE -ne 0) { throw "PC build failed with exit code $LASTEXITCODE" }
    } else {
        Write-Host "[1/5] Skipping PC build"
    }

    $releaseApk = Join-Path $Root "android\app\build\release\vircam-release.apk"
    if ($ApkPath) {
        $resolvedApk = (Resolve-Path $ApkPath).Path
        Write-Host "[2/5] Using APK: $resolvedApk"
    } elseif ($SkipAndroidBuild) {
        if (-not (Test-Path $releaseApk)) { throw "Release APK not found: $releaseApk" }
        $resolvedApk = $releaseApk
        Write-Host "[2/5] Using existing release APK"
    } else {
        Write-Host "[2/5] Building Android release APK..."
        if (-not $env:VIRCAM_KEYSTORE_PASS) {
            throw "VIRCAM_KEYSTORE_PASS is required to build a release APK. Create a keystore with android/tools/create-keystore.sh, or pass -SkipAndroidBuild / -ApkPath."
        }
        $bash = Find-Bash
        if (-not $bash) { throw "Git Bash (bash.exe) was not found. Set VIRCAM_BASH or pass -SkipAndroidBuild." }
        $env:VIRCAM_VERSION_NAME = $Version
        if (-not $env:VIRCAM_VERSION_CODE) { $env:VIRCAM_VERSION_CODE = "1" }
        & $bash "android/tools/build-release.sh"
        if ($LASTEXITCODE -ne 0) { throw "Android release build failed with exit code $LASTEXITCODE" }
        $resolvedApk = $releaseApk
    }
    if (-not (Test-Path $resolvedApk)) { throw "APK not found: $resolvedApk" }

    if (-not $PlatformTools) {
        if ($env:VIRCAM_PLATFORM_TOOLS) {
            $PlatformTools = $env:VIRCAM_PLATFORM_TOOLS
        } elseif ($env:ANDROID_HOME) {
            $PlatformTools = Join-Path $env:ANDROID_HOME "platform-tools"
        } elseif ($env:ANDROID_SDK_ROOT) {
            $PlatformTools = Join-Path $env:ANDROID_SDK_ROOT "platform-tools"
        } else {
            $PlatformTools = Join-Path $env:LOCALAPPDATA "Android\Sdk\platform-tools"
        }
    }
    if (-not (Test-Path $PlatformTools)) { throw "Android platform-tools not found: $PlatformTools" }

    $buildDir = Join-Path $PcDir "build\$Configuration"
    $stage = Join-Path $Root "dist\VirCam-$Version"
    $payload = Join-Path $stage "payload"
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Path $payload -Force | Out-Null

    Write-Host "[3/5] Staging payload..."
    Copy-Item (Join-Path $buildDir "vircam_setup.exe") (Join-Path $stage "VirCamSetup.exe") -Force
    foreach ($name in @("vircam_tray.exe", "vircam_source.dll")) {
        $source = Join-Path $buildDir $name
        if (-not (Test-Path $source)) { throw "PC build output missing: $source" }
        Copy-Item $source (Join-Path $payload $name) -Force
    }
    # The phone app is installed separately by the user, not pushed automatically by the PC.
    Copy-Item $resolvedApk (Join-Path $stage "VirCam-Android.apk") -Force
    foreach ($name in @("adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll")) {
        $source = Join-Path $PlatformTools $name
        if (-not (Test-Path $source)) { throw "platform-tools file missing: $source" }
        Copy-Item $source (Join-Path $payload $name) -Force
    }
    $notice = Join-Path $PlatformTools "NOTICE.txt"
    if (Test-Path $notice) {
        Copy-Item $notice (Join-Path $payload "adb-NOTICE.txt") -Force
    }

    Write-Host "[4/5] Signing..."
    $signFiles = @(
        (Join-Path $stage "VirCamSetup.exe"),
        (Join-Path $payload "vircam_tray.exe"),
        (Join-Path $payload "vircam_source.dll")
    )
    if ($CertPfx -and $CertPassword) {
        $resolvedPfx = (Resolve-Path $CertPfx).Path
        $signtool = Find-SignTool
        if (-not $signtool) { throw "signtool.exe was not found. Install the Windows SDK or set VIRCAM_SIGNTOOL." }
        $signArgs = @("sign", "/fd", "SHA256", "/f", $resolvedPfx, "/p", $CertPassword)
        if ($TimestampUrl) { $signArgs += @("/tr", $TimestampUrl, "/td", "SHA256") }
        $signArgs += $signFiles
        & $signtool @signArgs
        if ($LASTEXITCODE -ne 0) { throw "signtool failed with exit code $LASTEXITCODE" }
        Write-Host "    PC binaries signed with $resolvedPfx"
        if (-not $TimestampUrl) {
            Write-Host "    No timestamp server configured (set VIRCAM_TIMESTAMP_URL for a timestamped signature)."
        }
    } else {
        Write-Host "    VIRCAM_CERT_PFX / VIRCAM_CERT_PASSWORD not set; PC binaries remain unsigned."
    }

    Write-Host "[5/5] Creating ZIP..."
    $zip = Join-Path $Root "dist\VirCam-$Version-win-x64.zip"
    if (-not $NoZip) {
        if (Test-Path $zip) { Remove-Item -Force $zip }
        Compress-Archive -Path (Join-Path $stage "*") -DestinationPath $zip
    }

    Write-Host ""
    Write-Host "Setup folder: $stage"
    if (-not $NoZip) { Write-Host "ZIP package:  $zip" }
    Write-Host "Phone APK:    $(Join-Path $stage 'VirCam-Android.apk')"
    Write-Host "Payload files:"
    Get-ChildItem $payload | ForEach-Object { Write-Host ("  {0,-24} {1,10:N0} bytes" -f $_.Name, $_.Length) }
} finally {
    Pop-Location
}
