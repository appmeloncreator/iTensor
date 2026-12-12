#!/bin/sh
# ph.sh 'command': one command on the phone, /var/jb's tools in PATH
exec ssh -i "$(dirname "$0")/id_phone" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=8 root@169.254.7.2 "export PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:\$PATH; $*"
