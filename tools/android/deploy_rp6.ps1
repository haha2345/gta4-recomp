<#
.SYNOPSIS
    Retroid Pocket 6 ADB deployment & BYOG verification script for gta4-recomp.
.DESCRIPTION
    1. Installs build\android_arm64\gta4-recomp-rp6.apk via ADB (Turnip v25.3.0-R11 + baked MiSans/RP6 assets bundled).
    2. Grants MANAGE_EXTERNAL_STORAGE (All Files Access) via appops so Android 11+ can read /sdcard/Download/GTAIV-RP6.
    3. Optionally pushes baked clean-room assets (build\assets\*) to device staging dir if needed.
    4. Verifies BYOG GTA IV: The Complete Edition files on device (/sdcard/Download/GTAIV-RP6 or /storage/emulated/0/GTAIV).
    5. Optionally runs tools\qa\rp6_hw_bench.py for hardware thermal/FPS soak benchmarking.
.EXAMPLE
    .\tools\android\deploy_rp6.ps1
    .\tools\android\deploy_rp6.ps1 -DeviceDir "/sdcard/Download/GTAIV-RP6" -PushBakedAssets -RunBench
#>
param(
    [string]$AdbPath = "D:\BaiduNetdiskDownload\wushuang7\DW8_RP6_Test\platform-tools\adb.exe",
    [string]$GameDir = "D:\BaiduNetdiskDownload\Grand Theft Auto IV-TCE",
    [string]$DeviceDir = "/sdcard/Download/GTAIV-RP6",
    [switch]$PushBakedAssets,
    [switch]$PushByogGameFiles,
    [switch]$RunBench
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path "$PSScriptRoot\..\..").Path
$ApkPath  = Join-Path $RepoRoot "build\android_arm64\gta4-recomp-rp6.apk"

if (-not (Test-Path $AdbPath)) {
    $cmd = Get-Command adb -ErrorAction SilentlyContinue
    if ($null -eq $cmd) {
        throw "adb.exe not found at '$AdbPath' and 'adb' not in PATH."
    }
    $AdbPath = $cmd.Source
}

if (-not (Test-Path $ApkPath)) {
    throw "APK not found at $ApkPath. Run tools/android/build_apk.sh in WSL2 first."
}

Write-Host "=== [1/4] Checking ADB Device ===" -ForegroundColor Cyan
$devs = (& $AdbPath devices) -join "`n"
Write-Host $devs
if ($devs -notmatch "\tdevice(\r|\n|$)") {
    throw "No authorized Retroid Pocket 6 device detected via $AdbPath."
}

Write-Host "`n=== [2/4] Installing Signed RP6 APK ===" -ForegroundColor Cyan
& $AdbPath install -r "$ApkPath"
if ($LASTEXITCODE -ne 0) {
    throw "adb install failed (exit code $LASTEXITCODE)"
}

# Pre-grant All Files Access on Android 11+ (best-effort)
& $AdbPath shell appops set --uid com.gta4recomp MANAGE_EXTERNAL_STORAGE allow 2>$null | Out-Null
Write-Host "[OK] Installed com.gta4recomp and requested MANAGE_EXTERNAL_STORAGE." -ForegroundColor Green

if ($PushBakedAssets) {
    Write-Host "`n=== [2b] Pushing Clean-Room Baked Assets -> $DeviceDir/rp6_assets ===" -ForegroundColor Cyan
    $AssetsDir = Join-Path $RepoRoot "build\assets"
    & $AdbPath shell "mkdir -p '$DeviceDir/rp6_assets'"
    foreach ($asset in @("rp6_fonts.pak", "rp6_font_metrics.bin", "rp6_buttons.pak")) {
        $src = Join-Path $AssetsDir $asset
        if (-not (Test-Path $src)) {
            throw "Missing baked asset: $src"
        }
        & $AdbPath push "$src" "$DeviceDir/rp6_assets/$asset"
        if ($LASTEXITCODE -ne 0) {
            throw "adb push failed for $asset"
        }
    }
}

if ($PushByogGameFiles) {
    Write-Host "`n=== [3a] Pushing User-Supplied BYOG GTA IV Files -> $DeviceDir ===" -ForegroundColor Cyan
    if (-not (Test-Path (Join-Path $GameDir "GTAIV.exe"))) {
        throw "GTAIV.exe not found in $GameDir"
    }
    & $AdbPath shell "mkdir -p '$DeviceDir'"
    & $AdbPath push "$GameDir\." "$DeviceDir/"
    if ($LASTEXITCODE -ne 0) {
        throw "adb push of BYOG game directory failed"
    }
}

Write-Host "`n=== [3/4] Verifying Device BYOG Directory ($DeviceDir) ===" -ForegroundColor Cyan
$verifyCmd = "for f in GTAIV.exe common/text/american.gxt TLAD/common/text/american.gxt TBoGT/common/text/american.gxt; do if [ -f '$DeviceDir/'`$f ]; then echo OK:`$f; else echo MISSING:`$f; fi; done"
$verifyOut = & $AdbPath shell $verifyCmd
Write-Host ($verifyOut -join "`n")

if ($RunBench) {
    Write-Host "`n=== [4/4] Running RP6 Hardware Bench (tools/qa/rp6_hw_bench.py) ===" -ForegroundColor Cyan
    $BenchScript = Join-Path $RepoRoot "tools\qa\rp6_hw_bench.py"
    if (-not (Test-Path $BenchScript)) {
        throw "Hardware bench script not found: $BenchScript"
    }
    & python $BenchScript --adb "$AdbPath" --package "com.gta4recomp"
    if ($LASTEXITCODE -ne 0) {
        throw "rp6_hw_bench.py exited with code $LASTEXITCODE"
    }
} else {
    Write-Host "`n=== [4/4] Deployment Complete ===" -ForegroundColor Green
    Write-Host "Tip: Monitor native logs on PC:" -ForegroundColor Yellow
    Write-Host "  `"$AdbPath`" logcat -s GTA4Native GTA4JNI GTA4Adreno AdrenoTools SDL" -ForegroundColor Gray
}
