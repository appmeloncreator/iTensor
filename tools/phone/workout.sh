i=0; while [ $i -lt 90 ]; do ps -A -o comm | grep -q "SpringBoard$" && break; sleep 5; i=$((i+1)); done; sleep 50
T=/hakios/bin/rwtouch
$T swipe 0.5 0.99 0.5 0.3 250 wait 3 tap 0.68 0.583 wait 2
n=0; while [ $n -lt ${1:-5} ]; do $T swipe 0.9 0.005 0.9 0.5 300 wait 2 swipe 0.5 0.99 0.5 0.5 200 wait 2 swipe 0.85 0.5 0.15 0.5 200 wait 2 tap 0.615 0.345 wait 3 tap 0.5 0.9 wait 2 tap 0.385 0.57 wait 6 swipe 0.5 0.99 0.5 0.4 200 wait 2 swipe 0.15 0.5 0.85 0.5 200 wait 2 tap 0.157 0.69 wait 5 swipe 0.5 0.8 0.5 0.25 400 wait 2 swipe 0.5 0.99 0.5 0.4 200 wait 2; n=$((n+1)); done
/hakios/bin/hkshot log > /var/tmp/k.log
echo "OOM $(grep -a -c OutOfMemory /var/tmp/k.log) refused $(grep -a -c 'refused: no memory' /var/tmp/k.log) faults $(grep -a -c 'fault: signal' /var/tmp/k.log) restricted-none $(grep -a -c 'restricted allocator gave none' /var/tmp/k.log)"
grep -a -E "fault: signal|fault: lr" /var/tmp/k.log | head -6 | cut -c1-170
uptime
ps -A -o pid,etime,comm | grep -E "SpringBoard$|backboardd$"
