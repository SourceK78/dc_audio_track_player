# Windows から gdplayer.elf をビルドする。
# WSL の Ubuntu の中の Docker (kazade/dreamcast-sdk) で scripts/build.sh を実行する。
#   使い方:  powershell -ExecutionPolicy Bypass -File scripts\build.ps1
#   デバッグビルド (テレビ画面の最下行に SD ログの状態を出す):
#            powershell -ExecutionPolicy Bypass -File scripts\build.ps1 -DebugBuild
#   CD-R 用の gdplayer.cdi も作る:
#            powershell -ExecutionPolicy Bypass -File scripts\build.ps1 -Cdi
#   (両方を付けてもよい)
# 初回の準備は README の「ビルド」を参照。
param([switch]$DebugBuild, [switch]$Cdi)
$ErrorActionPreference = 'Stop'
$distro = if ($env:GDPLAYER_WSL_DISTRO) { $env:GDPLAYER_WSL_DISTRO } else { 'Ubuntu' }
$root   = Split-Path -Parent $PSScriptRoot

$mode = if ($DebugBuild) { 'debug' } else { 'release' }
$cdiArg = if ($Cdi) { 'cdi' } else { 'nocdi' }
wsl.exe -d $distro -u root --cd $root -- sh scripts/build-wsl.sh $mode $cdiArg
if ($LASTEXITCODE -ne 0) { throw "build failed (exit $LASTEXITCODE)" }
