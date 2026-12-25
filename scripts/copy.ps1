# Build MemoryWatchdog and copy it straight to the Quest mods folder.
# Usage: powershell -NoProfile -ExecutionPolicy Bypass -File ./scripts/copy.ps1 [-SkipBuild] [-NoLaunch]

param(
    [switch]$SkipBuild,
    [switch]$NoLaunch
)

$ErrorActionPreference = "Stop"

$ProjectDir = Split-Path -Parent $PSScriptRoot
$BuildDir = Join-Path $ProjectDir "build"
$SoPath = Join-Path $BuildDir "libmemorywatchdog.so"
$ModsDir = "/sdcard/ModData/com.beatgames.beatsaber/Modloader/mods/"
$AppId = "com.beatgames.beatsaber"

function Find-Adb {
    $cmd = Get-Command "adb" -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $sdk = $env:ANDROID_HOME
    if (-not $sdk) { $sdk = $env:ANDROID_SDK_ROOT }
    $candidates = @()
    if ($sdk) { $candidates += (Join-Path $sdk "platform-tools/adb.exe") }
    $candidates += (Join-Path $env:LOCALAPPDATA "Android/Sdk/platform-tools/adb.exe")
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    throw "adb not found. Install Android platform-tools or put adb on PATH."
}

# Run adb and capture all output, so the adb server does not keep the qpm output open.
function Invoke-Adb {
    param([string[]]$AdbArgs)
    $prev = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    $allArgs = @($script:adbPrefix) + @($AdbArgs)
    $out = & $script:adb @allArgs 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = $prev
    return @{ Code = $code; Out = $out }
}

if (-not $SkipBuild) {
    Write-Host "Building MemoryWatchdog..."
    $cmake = "cmake"
    $cmd = Get-Command "cmake" -ErrorAction SilentlyContinue
    if (-not $cmd -and (Test-Path "C:\Program Files\CMake\bin\cmake.exe")) {
        $cmake = "C:\Program Files\CMake\bin\cmake.exe"
    }
    if (-not (Test-Path (Join-Path $BuildDir "CMakeCache.txt"))) {
        & $cmake -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -B $BuildDir -S $ProjectDir
        if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
    }
    & $cmake --build $BuildDir
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
} elseif (-not (Test-Path $SoPath)) {
    throw "No build found at $SoPath. Run without -SkipBuild first."
}

$script:adb = Find-Adb
$script:adbPrefix = @()

$r = Invoke-Adb @("devices")
$devices = $r.Out | Select-String -Pattern "\tdevice$"
if (-not $devices) {
    throw "No Quest connected. Connect the headset with USB, allow USB debugging, then run again."
}

# If adb sees more than one device (for example USB and wireless), pick one serial.
$serials = @($r.Out | ForEach-Object { "$_" } | Where-Object { $_ -match "\tdevice" } | ForEach-Object { ($_ -split "\s+")[0] })
if ($serials.Count -gt 1) {
    $serial = $serials | Where-Object { $_ -notmatch ":" } | Select-Object -First 1
    if (-not $serial) { $serial = $serials[0] }
    Write-Host "Multiple devices found. Using $serial."
    $script:adbPrefix = @("-s", $serial)
}

Write-Host "Stopping Beat Saber..."
Invoke-Adb @("shell", "am", "force-stop", $AppId) | Out-Null

Write-Host "Copying to $ModsDir ..."
$r = Invoke-Adb @("shell", "mkdir", "-p", $ModsDir)
if ($r.Code -ne 0) { throw "Could not create the mods folder on the Quest." }

$r = Invoke-Adb @("push", $SoPath, ($ModsDir + "libmemorywatchdog.so"))
if ($r.Code -ne 0) { throw ("adb push failed: " + ($r.Out -join "`n")) }

Write-Host "Copied libmemorywatchdog.so to the Quest."

if (-not $NoLaunch) {
    Write-Host "Starting Beat Saber..."
    Invoke-Adb @("shell", "monkey", "-p", $AppId, "-c", "android.intent.category.LAUNCHER", "1") | Out-Null
}

Write-Host "Done."
