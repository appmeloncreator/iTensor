# Flash the system image's sparse pieces (\\wsl$\...\hk\out\simg\system27.NN.simg) to userdata, in order. Does not reboot.

$d = '\\wsl.localhost\Ubuntu\home\melono\hk\out\simg'
fastboot getvar current-slot
foreach ($f in Get-ChildItem $d\system27.*.simg | Sort-Object Name) {
  Write-Output "== $($f.Name)"
  fastboot flash userdata $f.FullName
  if ($LASTEXITCODE -ne 0) { Write-Output "FAILED at $($f.Name)"; exit 1 }
}
Write-Output 'SYSTEM-FLASHED'
