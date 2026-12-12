cd ~/hk/hakios-xnu-kernel
python3 tools/components.py 2>&1 | head -40
grep -n "git clone\|curl\|wget\|fetch" kernel/assemble.sh | head -15
