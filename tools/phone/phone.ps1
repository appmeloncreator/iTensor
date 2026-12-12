# phone.ps1 [command...]  -- a shell on the phone over the USB cable (usbnet=1), or one command
$k = Join-Path $PSScriptRoot 'id_phone'
ssh -i $k -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o ConnectTimeout=5 root@169.254.7.2 @args
