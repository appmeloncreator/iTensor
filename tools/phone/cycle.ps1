# cycle.ps1 IMG: phone (over SSH) into fastboot, flash IMG to boot_b, reboot, wait for SSH
param([string]$img)
$S = $PSScriptRoot
$fb = 'C:\Users\AJ\AppData\Local\Microsoft\WinGet\Packages\Google.PlatformTools_Microsoft.Winget.Source_8wekyb3d8bbwe\platform-tools\fastboot.exe'
$W = 'C:\Users\AJ\AppData\Local\Claude-Data\claude_pzs8sxrjxfjjc\scratch-workspaces\9322b978-c326-4a73-8c6f-8a5aa44d1b98\ca9532c0-6a26-486f-9036-58ebad2cfe31\scratch-2026-12-05-804071\work\flashed'
Copy-Item '\\wsl.localhost\Ubuntu\home\melono\hk\out\caiman-hakios-flash-userdata-metal.img' "$W\$img" -Force
if (-not ((& $fb devices 2>$null) -match 'fastboot')) {
  $ip = if (Get-NetIPAddress -IPAddress 10.77.0.1 -ErrorAction SilentlyContinue) { '10.77.0.2' } else { '169.254.7.2' }
  ssh -i "$S\id_phone" -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR -o ConnectTimeout=8 "root@$ip" '/hakios/bin/hkreboot fastboot' 2>$null
  $t = Get-Date; while (((Get-Date) - $t).TotalSeconds -lt 120 -and -not ((& $fb devices 2>$null) -match 'fastboot')) { Start-Sleep 2 }
}
if (-not ((& $fb devices 2>$null) -match 'fastboot')) { 'NOT IN FASTBOOT'; exit 2 }
Set-Location $W; & "$S\mflash.ps1" $img | Select-String 'boot_b|Rebooting|FAIL'
$t = Get-Date
while (((Get-Date) - $t).TotalMinutes -lt 10) {
  if ((Test-NetConnection 169.254.7.2 -Port 22 -InformationLevel Quiet -WarningAction SilentlyContinue) -or ((Get-NetIPAddress -IPAddress 10.77.0.1 -ErrorAction SilentlyContinue) -and (Test-NetConnection 10.77.0.2 -Port 22 -InformationLevel Quiet -WarningAction SilentlyContinue))) { "SSH UP after $([int]((Get-Date)-$t).TotalSeconds) s"; exit 0 }
  Start-Sleep 5
}
'NO SSH after 10 min'; exit 3
