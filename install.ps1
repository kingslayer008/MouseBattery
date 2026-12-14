# Installs MouseBattery for the current user (no admin required).
#
#   powershell -ExecutionPolicy Bypass -File install.ps1
#   powershell -ExecutionPolicy Bypass -File install.ps1 -NoStartup
param(
    [switch]$NoStartup
)

$ErrorActionPreference = 'Stop'

$source = Join-Path $PSScriptRoot 'dist\MouseBattery.exe'
if (-not (Test-Path $source)) {
    throw "dist\MouseBattery.exe not found. Run build.ps1 first."
}

$installDir = Join-Path $env:LOCALAPPDATA 'MouseBattery'
$target = Join-Path $installDir 'MouseBattery.exe'

Get-Process MouseBattery -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 400

New-Item -ItemType Directory -Force -Path $installDir | Out-Null
Copy-Item $source $target -Force

$runKey = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
if ($NoStartup) {
    Remove-ItemProperty -Path $runKey -Name MouseBattery -ErrorAction SilentlyContinue
    New-Item -Path 'HKCU:\Software\MouseBattery' -Force | Out-Null
    Set-ItemProperty -Path 'HKCU:\Software\MouseBattery' -Name Autostart -Value 0 -Type DWord
} else {
    Set-ItemProperty -Path $runKey -Name MouseBattery -Value "`"$target`""
}

Start-Process $target
Write-Host ""
Write-Host "Installed to $target"
if ($NoStartup) {
    Write-Host "Auto-start is disabled."
} else {
    Write-Host "Starts automatically at sign-in (toggle with right-click > Start with Windows)."
}
Write-Host "Uninstall with: powershell -ExecutionPolicy Bypass -File uninstall.ps1"
