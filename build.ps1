# Builds MouseBattery.exe with the portable Zig C toolchain.
#
#   powershell -ExecutionPolicy Bypass -File build.ps1
#
# The toolchain is looked up, in order, from:
#   * $env:ZIG            (path to zig.exe)
#   * .\toolchain\zig\zig.exe
#   * zig.exe on PATH
param(
    [string]$OutputDir = "$PSScriptRoot\dist"
)

$ErrorActionPreference = 'Stop'

function Find-Zig {
    if ($env:ZIG -and (Test-Path $env:ZIG)) { return $env:ZIG }
    $local = Join-Path $PSScriptRoot 'toolchain\zig\zig.exe'
    if (Test-Path $local) { return $local }
    $cmd = Get-Command zig.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    throw 'zig.exe not found. Set $env:ZIG to zig.exe or put it on PATH.'
}

$zig = Find-Zig
$src = Join-Path $PSScriptRoot 'src\main.c'
$rc  = Join-Path $PSScriptRoot 'src\app.rc'
New-Item -ItemType Directory -Force -Path $OutputDir | Out-Null
$out = Join-Path $OutputDir 'MouseBattery.exe'

$common = @(
    'cc', '-target', 'x86_64-windows-gnu',
    '-std=c11', '-O2', '-s', '-fno-exceptions', '-fno-rtti',
    '-Wall', '-Wextra', '-Wno-unused-parameter',
    '-DUNICODE', '-D_UNICODE',
    '-Wl,--subsystem,windows'
)

$libs = @('-luser32', '-lgdi32', '-lshell32', '-ladvapi32', '-lcfgmgr32', '-lhid')

$res = $null
if (Test-Path $rc) {
    $res = Join-Path $OutputDir 'app.res'
    Write-Host "Resources -> $res"
    & $zig rc -- $rc $res
    if ($LASTEXITCODE -ne 0) { throw "resource compile failed ($LASTEXITCODE)" }
}

$argsList = $common + @('-municode', $src)
if ($res) { $argsList += $res }
$argsList += $libs + @('-o', $out)

Write-Host "Compiling -> $out"
& $zig @argsList
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }

$item = Get-Item $out
Write-Host ("Built {0}  ({1:N0} bytes)" -f $item.FullName, $item.Length)


