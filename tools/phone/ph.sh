#!/bin/bash
# ph.sh 'command': one command on the phone, /var/jb's tools in PATH. The phone: 10.77.0.2 (the cable's own subnet,
# the PC given 10.77.0.1 by the phone's DHCP), or 169.254.7.2 (link-local) when the PC has no 10.77 address yet.
D="$(dirname "$0")"
IP=169.254.7.2
if powershell.exe -NoProfile -c "if (Get-NetIPAddress -IPAddress 10.77.0.1 -ErrorAction SilentlyContinue) { exit 0 } else { exit 1 }" >/dev/null 2>&1; then IP=10.77.0.2; fi
[ -n "$PHONE_IP" ] && IP=$PHONE_IP
exec ssh -i "$D/id_phone" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8 root@$IP "export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:\$PATH; $*"
