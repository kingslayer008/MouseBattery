# Removes the installed MouseBattery widget and its settings.
param(
    [switch]$KeepSettings
)

$ErrorActionPreference = 'Stop'

Get-Process MouseBattery -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 400

Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' `
    -Name MouseBattery -ErrorAction SilentlyContinue

if (-not $KeepSettings) {
    Remove-Item -Path 'HKCU:\Software\MouseBattery' -Recurse -Force -ErrorAction SilentlyContinue
}

$installDir = Join-Path $env:LOCALAPPDATA 'MouseBattery'
if (Test-Path $installDir) {
    Remove-Item -Path $installDir -Recurse -Force
}

Write-Host "MouseBattery removed."
