#!/bin/sh
# swipetest.sh: home screen, 6 page swipes, then the framebuffer's fps / panel lines from the kernel log
D=$(dirname "$0")
"$D/ph.sh" 'killall Photos Preferences 2>/dev/null; rwtouch swipe 0.5 0.97 0.5 0.4; sleep 1; rwtouch swipe 0.5 0.97 0.5 0.4; sleep 2; m=$(/hakios/bin/hkshot log 2>/dev/null | wc -l); for i in 1 2 3; do rwtouch swipe 0.85 0.5 0.15 0.5; sleep 0.6; rwtouch swipe 0.15 0.5 0.85 0.5; sleep 0.6; done; sleep 5; /hakios/bin/hkshot log 2>/dev/null | tail -n +$m | grep -a -E "fps:|panel:|frames in" | cut -c1-330'
