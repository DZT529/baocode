$ErrorActionPreference = 'Stop'
$AddonDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$AppDir = 'D:\AI\BaoCode'
$Bridge = Join-Path $AddonDir 'baocode-privacy-bridge.exe'
$Payload = Join-Path $AddonDir 'payload\bao_screen_plugin.dll'
$p = Start-Process -FilePath $Bridge -ArgumentList @('--probe-abi', $AppDir, $Payload) -Wait -PassThru
if ($p.ExitCode -ne 0) { throw "当前新版本 Flutter ABI 不兼容 (code=$($p.ExitCode))，已保持官方原版 DLL 不变。" }
$running = @(Get-Process -Name 'baocode' -ErrorAction SilentlyContinue)
if ($running.Count -gt 0) { throw '请先退出 BaoCode 主窗口后再运行此一键重挂脚本。' }
Copy-Item -LiteralPath (Join-Path $AppDir 'bao_screen_plugin.dll') -Destination (Join-Path $AppDir 'bao_screen_plugin.dll.official.bak') -Force
Copy-Item -LiteralPath $Payload -Destination (Join-Path $AppDir 'bao_screen_plugin.dll') -Force
Write-Output '外挂 DLL 重新挂载完成，现在可以直接打开 BaoCode。'