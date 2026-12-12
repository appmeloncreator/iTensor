param([string]$name)
Set-Location 'C:\Users\AJ\AppData\Local\Claude-Data\claude_pzs8sxrjxfjjc\scratch-workspaces\9322b978-c326-4a73-8c6f-8a5aa44d1b98\ca9532c0-6a26-486f-9036-58ebad2cfe31\scratch-2026-12-05-804071\work\flashed'
$fb='C:\Users\AJ\AppData\Local\Microsoft\WinGet\Packages\Google.PlatformTools_Microsoft.Winget.Source_8wekyb3d8bbwe\platform-tools\fastboot.exe'
$img=(Resolve-Path $name).Path
$j = Start-Job { cmd /c "`"$using:fb`" getvar current-slot 2>&1"; cmd /c "`"$using:fb`" flash boot_b `"$using:img`" 2>&1"; cmd /c "`"$using:fb`" reboot 2>&1" }
if (Wait-Job $j -Timeout 120) { Receive-Job $j } else { 'timeout'; Stop-Job $j }
