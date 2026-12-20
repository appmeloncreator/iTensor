# The modem (its radio off) and then the GNSS receiver it loads, at every boot: iOS's gpsd finds a running receiver when an application asks
# where the phone is, and the receiver rests while none does. Run by rc.jobs. Needs the files of /var/hakios/modem; without them nothing happens.
# A boot that ends during the start leaves "trying" behind: after two in a row nothing is started any more, until that file is removed.
export PATH=/var/jb/usr/sbin:/var/jb/usr/bin:/var/jb/sbin:/var/jb/bin:/usr/sbin:/usr/bin:/sbin:/bin
D=/var/hakios/modem
W=45
[ -f $D/kepler.bin ] && [ -f $D/gnss-cfg.bin ] && [ -f $D/gnss-start.bin ] && [ -f $D/nv_normal.bin ] || exit 0
sleep $W
L=$D/autostart.log
get() { sysctl -n kern.hakios.$1 2>/dev/null; }
tries=0
[ -f $D/trying ] && read tries < $D/trying
case "$tries" in 0|1|2) ;; *) tries=1 ;; esac
if [ $tries -ge 2 ]; then
	echo "not started: two boots ended during the start (remove $D/trying to try again)" > $L
	exit 0
fi
[ "$(get modem_run)" = 0 ] || { echo "not started: the modem is already at step $(get modem_run)" > $L; exit 0; }
echo $((tries + 1)) > $D/trying
sync
sysctl kern.hakios.modem_listen=4 kern.hakios.modem_radio=0 kern.hakios.modem_run=9 > /dev/null
n=0
while [ $n -lt 40 ] && [ "$(get modem_run)" != 9 ]; do sleep 1; n=$((n + 1)); done
m=$n
if [ "$(get modem_run)" = 9 ]; then
	sleep 2
	for again in 1 2 3; do
		sysctl kern.hakios.gps_run=3 > /dev/null 2>&1
		n=0
		while [ $n -lt 15 ] && [ "$(get gps_state)" != 3 ]; do sleep 1; n=$((n + 1)); done
		[ "$(get gps_state)" = 3 ] && break
	done
fi
echo "modem step $(get modem_run) after $m s, receiver state $(get gps_state), try $again" > $L
sleep 20
rm -f $D/trying
sync
