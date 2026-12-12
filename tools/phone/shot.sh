#!/bin/sh
# shot.sh NAME: the phone's panel to shots/NAME.png
D=$(dirname "$0"); mkdir -p "$D/shots"
"$D/ph.sh" '/hakios/bin/hkshot' > "$D/shots/$1.raw" && python "$D/rawpng.py" "$D/shots/$1.raw" "$D/shots/$1.png" && rm -f "$D/shots/$1.raw"
