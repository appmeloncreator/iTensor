set -e
export PATH=~/hk/hostdeps/bin:$PATH
cd ~/hk/hakios-xnu-kernel
unzip -l ~/hk/ipsw/iPhone12,1_27.2_24B119_Restore.ipsw | tail -1
bash darwin/tools/unpack.sh ~/hk/ipsw/iPhone12,1_27.2_24B119_Restore.ipsw ../ios27
ls -la ../ios27
du -sh ../ios27
