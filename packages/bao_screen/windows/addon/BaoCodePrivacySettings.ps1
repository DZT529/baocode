param([switch]$Gui, [switch]$Status)
$ErrorActionPreference = 'Stop'
$AddonDir = Split-Path -Parent $MyInvocation.MyCommand.Definition
$RegPath = 'HKCU:\Software\BaoCode\RemotePrivacy'
if (-not (Test-Path $RegPath)) { New-Item -Path $RegPath -Force | Out-Null }
$DeployScript = 'C:\Users\PC\Documents\Codex\2026-12-05\x20\work\lockscreen-load-fix-20261207\Deploy.ps1'

function Get-AddonState {
  $p = Get-ItemProperty -Path $RegPath -ErrorAction SilentlyContinue
  $appDir = if ($p -and $p.AppDir) { [string]$p.AppDir } else { 'D:\AI\BaoCode' }
  $payloadDll = Join-Path $AddonDir 'payload\bao_screen_plugin.dll'
  $liveDll = Join-Path $appDir 'bao_screen_plugin.dll'
  $h1 = if (Test-Path $payloadDll) { (Get-FileHash $payloadDll -Algorithm SHA256).Hash } else { '' }
  $h2 = if (Test-Path $liveDll) { (Get-FileHash $liveDll -Algorithm SHA256).Hash } else { '' }
  $svc = Get-Service -Name 'BaoCodeVdd' -ErrorAction SilentlyContinue
  return [ordered]@{
    appDir = $appDir
    enabled = ($null -eq $p.Enabled -or [int]$p.Enabled -ne 0)
    lockOnExit = ($null -eq $p.LockOnExit -or [int]$p.LockOnExit -ne 0)
    autoUnlock = ($null -eq $p.AutoUnlock -or [int]$p.AutoUnlock -ne 0)
    dllMounted = ($h1 -ne '' -and $h1 -eq $h2)
    serviceRunning = ($null -ne $svc -and $svc.Status -eq 'Running')
  }
}

if ($Status) { [Console]::Out.WriteLine(((Get-AddonState) | ConvertTo-Json -Compress)); return }
if ($Gui) {
  Add-Type -AssemblyName System.Windows.Forms
  Add-Type -AssemblyName System.Drawing
  [System.Windows.Forms.Application]::EnableVisualStyles()
  $form = New-Object System.Windows.Forms.Form
  $form.Text = 'BaoCode 远程防窥外挂插件'
  $form.Size = New-Object System.Drawing.Size(470, 290)
  $form.StartPosition = 'CenterScreen'
  $form.FormBorderStyle = 'FixedDialog'
  $form.MaximizeBox = $false
  $form.TopMost = $true
  $form.Font = New-Object System.Drawing.Font('Microsoft YaHei UI', 9.5)

  $lbl = New-Object System.Windows.Forms.Label
  $lbl.Location = New-Object System.Drawing.Point(20, 16)
  $lbl.Size = New-Object System.Drawing.Size(420, 44)
  $form.Controls.Add($lbl)

  $refreshBanner = {
    $s = Get-AddonState
    $dTxt = if ($s.dllMounted) { '已挂载（兼容官方原版主程序）' } else { '检测到官方更新，待重新挂载' }
    $vTxt = if ($s.serviceRunning) { '运行中' } else { '未运行' }
    $lbl.Text = "外挂组件：$dTxt`r`n后台服务：$vTxt  |  支持官方应用内自动更新"
  }
  & $refreshBanner
  $cur = Get-AddonState
  $bridgeExe = Join-Path $AddonDir 'baocode-privacy-bridge.exe'

  $c1 = New-Object System.Windows.Forms.CheckBox
  $c1.Text = '启用远程隐私黑屏模式（手机远控期间关闭物理双屏）'
  $c1.Location = New-Object System.Drawing.Point(22, 72)
  $c1.Size = New-Object System.Drawing.Size(415, 28)
  $c1.Checked = $cur.enabled
  $c1.Add_CheckedChanged({ Set-ItemProperty -Path $RegPath -Name 'Enabled' -Value ([int]$c1.Checked) -Type DWord; & $bridgeExe --sync-state })
  $form.Controls.Add($c1)

  $c2 = New-Object System.Windows.Forms.CheckBox
  $c2.Text = '断开隐私远控时自动锁定电脑屏幕'
  $c2.Location = New-Object System.Drawing.Point(22, 108)
  $c2.Size = New-Object System.Drawing.Size(415, 28)
  $c2.Checked = $cur.lockOnExit
  $c2.Add_CheckedChanged({ Set-ItemProperty -Path $RegPath -Name 'LockOnExit' -Value ([int]$c2.Checked) -Type DWord; & $bridgeExe --sync-state })
  $form.Controls.Add($c2)

  $c3 = New-Object System.Windows.Forms.CheckBox
  $c3.Text = '手机连入自动免密解锁（仅在开启控制权限且黑屏后生效）'
  $c3.Location = New-Object System.Drawing.Point(22, 144)
  $c3.Size = New-Object System.Drawing.Size(420, 28)
  $c3.Checked = $cur.autoUnlock
  $c3.Add_CheckedChanged({ Set-ItemProperty -Path $RegPath -Name 'AutoUnlock' -Value ([int]$c3.Checked) -Type DWord; & $bridgeExe --sync-state })
  $form.Controls.Add($c3)

  $btnCheck = New-Object System.Windows.Forms.Button
  $btnCheck.Text = '检测 ABI 兼容性'
  $btnCheck.Location = New-Object System.Drawing.Point(22, 194)
  $btnCheck.Size = New-Object System.Drawing.Size(160, 34)
  $btnCheck.Add_Click({
    $s = Get-AddonState
    & $bridgeExe --probe-abi $s.appDir (Join-Path $AddonDir 'payload\bao_screen_plugin.dll')
    $msg = if ($LASTEXITCODE -eq 0) { "ABI 校验通过（退出码 0），外挂挂载正常：$($s.dllMounted)" } else { "ABI 校验返回码：$LASTEXITCODE" }
    & $refreshBanner
    [System.Windows.Forms.MessageBox]::Show($msg, 'BaoCode 外挂插件') | Out-Null
  })
  $form.Controls.Add($btnCheck)

  $btnClose = New-Object System.Windows.Forms.Button
  $btnClose.Text = '关闭'
  $btnClose.Location = New-Object System.Drawing.Point(330, 194)
  $btnClose.Size = New-Object System.Drawing.Size(100, 34)
  $btnClose.Add_Click({ $form.Close() })
  $form.Controls.Add($btnClose)

  [void]$form.ShowDialog()
}