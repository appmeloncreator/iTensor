#!/var/jb/bin/sh
# hakios-phone.sh: at boot, bring up VoLTE (IMS PDN + registration) on the Exynos 5400, then start
# caiman-telephonyd, the CallKit telephony provider (com.apple.coretelephony) the Phone app dials through.
# Started from /var/jb/prep.sh. Log: /var/log/hakios-phone.log. Nothing private is logged.
log() { echo "$(date +%H:%M:%S) $*" >> /var/log/hakios-phone.log; }
klog() { /hakios/bin/hkshot log | tr -d "\000" | grep -a "$1" | tail -1; }
[ -f /var/mobile/hakios-phone.off ] && { log "off (/var/mobile/hakios-phone.off)"; exit 0; }
# the call's audio route in iOS (receiver/speaker: proximity screen-off, Speaker button): libhakios-callroute in
# callservicesd and InCallService, through the kernel's library insertion; both started again to take it
L=/var/jb/usr/lib/libhakios-callroute.dylib
if [ -f $L ]; then
	cur=$(sysctl -n kern.exec_inject)
	case "$cur" in
	*libhakios-callroute*) ;;
	*) sysctl kern.exec_inject="$cur;$L callservicesd InCallService" >/dev/null && log "call route library inserted"
	   killall callservicesd InCallService 2>/dev/null ;;
	esac
fi
# texts in Messages: libhakios-sms in imagent (the modem's SMS over the kernel's sysctls)
L=/var/jb/usr/lib/libhakios-mmsgate.dylib
if [ ! -f /var/mobile/hakios-sms.off ]; then
	cur=$(sysctl -n kern.exec_inject)
	case "$cur" in
	*libhakios-mmsgate*) ;;
	*) sysctl kern.exec_inject="$cur;$L MobileSMS imagent MessagesViewService" >/dev/null && log "MMS gate library inserted" ;;
	esac
fi
L=/var/jb/usr/lib/libhakios-sms.dylib
if [ -f $L ] && [ ! -f /var/mobile/hakios-sms.off ]; then
	cur=$(sysctl -n kern.exec_inject)
	case "$cur" in
	*libhakios-sms*) ;;
	*) sysctl kern.exec_inject="$cur;$L imagent" >/dev/null && log "SMS library inserted"
	   killall imagent 2>/dev/null ;;
	esac
fi
# imagent (Messages' daemon) is not loaded at boot here: loaded and started once, with the SMS library in it
if [ ! -f /var/mobile/hakios-sms.off ]; then
	D=/var/db/com.apple.xpc.launchd/disabled.plist
	if grep -A1 "com.apple.imagent<" $D | grep -q "<true/>"; then
		sed "/com.apple.imagent<\/key>/{n;s/<true\/>/<false\/>/;}" $D > /tmp/hk-disabled.plist && cat /tmp/hk-disabled.plist > $D && log "imagent marked enabled in launchd state"
	fi
	launchctl enable system/com.apple.imagent 2>/dev/null; launchctl enable user/501/com.apple.imagent 2>/dev/null
	launchctl print user/501/com.apple.imagent >/dev/null 2>&1 || launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.imagent.plist 2>/dev/null
	launchctl kickstart user/501/com.apple.imagent 2>/dev/null && log "imagent started"
	# (12-22) the boot image's hkreboot disables imagent 30/60/90 s in (an old 12-15 setting, fixed in its source):
	# for 5 minutes, put it back whenever it is off
	(
		n=0
		while [ $n -lt 30 ]; do
			sleep 10
			n=$((n + 1))
			off=0
			grep -A1 "com.apple.imagent<" $D | grep -q "<true/>" && off=1
			launchctl print user/501/com.apple.imagent >/dev/null 2>&1 || off=1
			if [ $off = 1 ]; then
				sed "/com.apple.imagent<\/key>/{n;s/<true\/>/<false\/>/;}" $D > /tmp/hk-disabled.plist && cat /tmp/hk-disabled.plist > $D
				launchctl enable system/com.apple.imagent 2>/dev/null; launchctl enable user/501/com.apple.imagent 2>/dev/null
				launchctl bootstrap system /System/Library/LaunchDaemons/com.apple.imagent.plist 2>/dev/null
				launchctl kickstart user/501/com.apple.imagent 2>/dev/null
				log "imagent was turned off again: back on"
			fi
		done
	) </dev/null >/dev/null 2>&1 &
fi
launchctl load /var/jb/Library/LaunchDaemons/com.hakios.telephonyd.plist 2>/dev/null && log "telephonyd loaded"
# wait for the modem itself: never send it anything before it reports a signal (40-60 s after boot it is not
# up yet, and the VoLTE commands then hung the kernel until the watchdog reset it, 12-22)
n=0
until /hakios/bin/hkshot log | tr -d "\000" | grep -a -q "modem: .*the signal: .*LTE RSRP [1-9]"; do
	n=$((n + 1)); [ $n -gt 120 ] && { log "the modem never reported a signal: VoLTE not started"; exit 0; }
	sleep 5
done
log "modem has a signal"; sleep 10
# mobile data (for MMS): the internet bearer (CID 1, APN in /var/jb/hakios-data-pdn.hex) and hakios-datad's utun
data_up() {
	[ -f /var/mobile/hakios-data.off ] && return
	[ -f /var/jb/hakios-data-pdn.hex ] || return
	sleep 3
	for t in 1 2 3; do
		sysctl kern.hakios.modem_sit="0600 $(tr -d '\r\n' < /var/jb/hakios-data-pdn.hex)" >/dev/null 2>&1
		sleep 6
		[ -n "$(klog 'DATA: the internet bearer is up')" ] && { log "internet bearer up (try $t)"; break; }
	done
	/var/jb/usr/libexec/hakios-datad </dev/null >/dev/null 2>&1 &
	log "hakios-datad started"
	/var/jb/usr/libexec/hakios-mmsd </dev/null >/dev/null 2>&1 &
	log "hakios-mmsd started"
}

for try in 1 2 3 4 5; do
	if [ -n "$(klog 'IMS registration: state 2')" ]; then log "VoLTE registered"; exit 0; fi
	log "VoLTE try $try"
	sysctl kern.hakios.modem_sit='0625 0100' >/dev/null; sleep 1
	sysctl kern.hakios.modem_sit='0710 01' >/dev/null; sleep 5
	sysctl kern.hakios.modem_sit='0d39 0101' >/dev/null; sleep 1
	for pdn in 1 2 3; do
		sysctl kern.hakios.modem_sit="0600 020e0001494d530000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000003030000000000000000000000000000000000000000004001000002000000000000ffffffff00ffffffff0100000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000" >/dev/null 2>&1; r=$?
		for i in 1 2 3 4 5 6; do [ -n "$(klog 'IMS connection up')" ] && break; sleep 2; done
		[ -n "$(klog 'IMS connection up')" ] && break
		log "IMS connection not up (send $pdn: $r), again"; sleep 3
	done
	sysctl kern.hakios.modem_ims_register=1 >/dev/null
	for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do [ -n "$(klog 'IMS registration: state 2')" ] && { log "VoLTE registered (try $try)"; data_up; exit 0; }; sleep 2; done
	sleep 30
done
log "VoLTE did not register"
