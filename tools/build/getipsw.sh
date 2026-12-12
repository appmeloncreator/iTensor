set -e
mkdir -p ~/hk/ipsw && cd ~/hk/ipsw
F=iPhone12,1_27.2_24B119_Restore.ipsw
curl -fL -C - --retry 20 --retry-delay 5 -o $F -s -S \
  "https://updates.cdn-apple.com/2026FallFCS/22a2de9b-5ef9-44b7-9ace-62f861167fd8/$F"
ls -l $F
