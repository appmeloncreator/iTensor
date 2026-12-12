# tofastboot.ps1 -- restart the running phone into fastboot over SSH, then wait for it there
& (Join-Path $PSScriptRoot 'phone.ps1') 'sysctl -w kern.hakios.reboot=1'
for ($i = 0; $i -lt 60; $i++) { if ((fastboot devices) -match 'fastboot') { 'in fastboot'; exit 0 }; Start-Sleep 2 }
'not in fastboot after 2 minutes'; exit 1
