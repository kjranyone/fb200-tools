# Copyright (C) 2026 Andrii Shylenko
#
# This software is released under the MIT License.
# See the LICENSE file in the project root for full license information.

<#
.SYNOPSIS
Install a built APK on a connected Android device over adb.

.DESCRIPTION
Installs the APK with `adb install -r -d` (replace the installed app, keep its
data, allow a version downgrade) and starts the app afterwards.

Without -Apk, the newest mobile/build/app/outputs/flutter-apk/app-*.apk
from `flutter build apk` is used.

One ready device is used directly. With several, the devices are listed and a
number or serial is asked for; -Serial skips that prompt. Offline or
unauthorized devices are shown but not offered.

.EXAMPLE
PS> .\dev.ps1
.EXAMPLE
PS> .\dev.ps1 -Apk C:\downloads\app-debug.apk -Serial 8260b585 -NoLaunch
.EXAMPLE
PS> .\dev.ps1 -Clean

.PARAMETER Apk
APK file to install. Default: the newest app-*.apk under
mobile/build/app/outputs/flutter-apk/.

.PARAMETER Serial
Serial of the device to install to (first column of `adb devices`). Skips the
selection prompt.

.PARAMETER Clean
Uninstall the current app first, discarding its data.

.PARAMETER NoLaunch
Install only; do not start the app afterwards.
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [string] $Apk,
    [string] $Serial,
    [switch] $Clean,
    [switch] $NoLaunch
)

Set-StrictMode -Version Latest

$packageName = 'dev.fb200.fb200_nam'
$apkDir = Join-Path $PSScriptRoot 'mobile/build/app/outputs/flutter-apk'

function Fail([string] $message, [int] $code = 1) {
    Write-Host "error: $message" -ForegroundColor Red
    exit $code
}

function Find-Adb {
    $onPath = Get-Command adb -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }
    # Not on PATH: try the usual SDK locations.
    $exe = 'adb'
    if ($env:OS -eq 'Windows_NT') { $exe = 'adb.exe' }
    $roots = @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT)
    if ($env:LOCALAPPDATA) { $roots += Join-Path $env:LOCALAPPDATA 'Android/Sdk' }
    foreach ($root in $roots) {
        if (-not $root) { continue }
        $candidate = Join-Path $root "platform-tools/$exe"
        if (Test-Path -LiteralPath $candidate) { return $candidate }
    }
    return $null
}

function Find-Apk([string] $path) {
    if ($path) {
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
            Fail ('APK not found: {0}' -f $path)
        }
        return (Resolve-Path -LiteralPath $path).ProviderPath
    }
    $newest = Get-ChildItem -Path $apkDir -Filter 'app-*.apk' -File -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $newest) {
        Fail ('no APK under {0}. Build one with "flutter build apk --debug", or pass -Apk <path>.' -f $apkDir)
    }
    return $newest.FullName
}

function Get-Devices {
    $lines = & $adb devices -l 2>$null
    if ($LASTEXITCODE -ne 0) {
        Fail ('"adb devices" failed with exit code {0}' -f $LASTEXITCODE)
    }
    $ready = @()
    $blocked = @()
    foreach ($line in $lines) {
        $text = "$line".Trim()
        if (-not $text -or $text -match '^(List of devices|\*)') { continue }
        $parts = $text -split '\s+'
        $id = $parts[0]
        $state = $parts[1]
        $model = $parts | Where-Object { $_ -like 'model:*' } | Select-Object -First 1
        $label = if ($model) { $model.Substring(6) -replace '_', ' ' } else { $id }
        # The state words that follow (unauthorized, offline, no permissions ...).
        $reason = ($parts | Select-Object -Skip 1 | Where-Object { $_ -notmatch '^\w+:\S+$' }) -join ' '
        $entry = [pscustomobject]@{ Serial = $id; State = $state; Label = $label; Reason = $reason }
        if ($state -eq 'device') { $ready += $entry } else { $blocked += $entry }
    }
    [pscustomobject]@{ Ready = $ready; Blocked = $blocked }
}

function Select-Device($ready) {
    if ($Serial) {
        $chosen = $ready | Where-Object { $_.Serial -eq $Serial }
        if (-not $chosen) { Fail ('device "{0}" is not connected and ready (see: adb devices)' -f $Serial) }
        return $chosen
    }
    if ($ready.Count -eq 1) { return $ready[0] }

    Write-Host ''
    Write-Host 'Multiple Android devices are connected:'
    for ($i = 0; $i -lt $ready.Count; $i++) {
        Write-Host ('  [{0}] {1}  ({2})' -f ($i + 1), $ready[$i].Label, $ready[$i].Serial)
    }
    while ($true) {
        $answer = Read-Host ('Install to [1-{0}] or a serial; q cancels; -Serial skips this prompt' -f $ready.Count)
        if ($null -eq $answer -or "$answer".Trim() -eq '' -or "$answer".Trim() -eq 'q') {
            Fail 'cancelled.' 2
        }
        $answer = "$answer".Trim()
        if ($answer -match '^\d+$' -and [int] $answer -ge 1 -and [int] $answer -le $ready.Count) {
            return $ready[[int] $answer - 1]
        }
        $bySerial = $ready | Where-Object { $_.Serial -eq $answer }
        if ($bySerial) { return $bySerial }
        Write-Host '  Enter a number from the list, a serial, or q.' -ForegroundColor Yellow
    }
}

$adb = Find-Adb
if (-not $adb) {
    Fail 'adb not found. Install Android platform-tools (Android Studio SDK Manager) or set ANDROID_HOME.'
}
$apkPath = Find-Apk $Apk

$devices = Get-Devices
# adb can report a device as offline for a moment after its server starts.
$attempts = 0
while ($devices.Ready.Count -eq 0 -and $devices.Blocked.Count -gt 0 -and $attempts -lt 3) {
    $attempts++
    Start-Sleep -Seconds 1
    $devices = Get-Devices
}
if ($devices.Ready.Count -eq 0) {
    foreach ($b in $devices.Blocked) {
        Write-Host ('  {0}: {1}' -f $b.Label, $b.Reason) -ForegroundColor Yellow
    }
    Fail 'no Android device is ready. Connect one over USB, enable USB debugging and accept the authorization prompt.'
}

$device = Select-Device $devices.Ready
$file = Get-Item -LiteralPath $apkPath
Write-Host ''
Write-Host ('Installing {0} ({1:N1} MB, built {2:yyyy-MM-dd HH:mm})' -f $file.Name, ($file.Length / 1MB), $file.LastWriteTime)
Write-Host ('  -> {0} ({1})' -f $device.Label, $device.Serial)

if ($Clean) {
    Write-Host 'Uninstalling the current app first (-Clean)...'
    & $adb -s $device.Serial uninstall $packageName 2>&1 | Out-Null
}

$output = & $adb -s $device.Serial install -r -d $apkPath 2>&1
$text = ($output | ForEach-Object { "$_" }) -join ' '
if ($LASTEXITCODE -ne 0 -or $text -match 'Failure') {
    $output | ForEach-Object { Write-Host "  $_" -ForegroundColor Red }
    if ($text -match 'INSTALL_FAILED_(UPDATE_INCOMPATIBLE|VERSION_DOWNGRADE)') {
        Write-Host '  The installed app has a different signature or a newer version. Retry with -Clean to uninstall it first (discards its data).' -ForegroundColor Yellow
    }
    Fail ('adb install failed with exit code {0}' -f $LASTEXITCODE)
}
Write-Host 'Installed.' -ForegroundColor Green

if (-not $NoLaunch) {
    & $adb -s $device.Serial shell monkey -p $packageName -c android.intent.category.LAUNCHER 1 2>&1 | Out-Null
    if ($LASTEXITCODE -eq 0) {
        Write-Host ('Launched {0}.' -f $packageName)
    } else {
        Write-Host ('Could not launch {0}; start it on the device.' -f $packageName) -ForegroundColor Yellow
    }
}
