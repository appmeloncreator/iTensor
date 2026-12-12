set -e
B=~/hk/hostdeps/bin; mkdir -p $B
D=~/hk/hostdeps/dl-7zip; rm -rf $D; mkdir -p $D; cd $D
curl -fsSL -o 7z.tar.xz https://github.com/ip7z/7zip/releases/download/26.06/7z2606-linux-x64.tar.xz
tar xf 7z.tar.xz
cp 7zz $B/7zz && ln -sf 7zz $B/7z
D=~/hk/hostdeps/dl-ipsw; rm -rf $D; mkdir -p $D; cd $D
curl -fsSL -o ipsw.tar.gz https://github.com/blacktop/ipsw/releases/download/v3.1.760/ipsw_3.1.760_linux_x86_64.tar.gz
curl -fsSL -o checksums.txt https://github.com/blacktop/ipsw/releases/download/v3.1.760/checksums.txt || true
if [ -s checksums.txt ]; then grep " ipsw_3.1.760_linux_x86_64.tar.gz$" checksums.txt | sed 's/ipsw_3.1.760_linux_x86_64.tar.gz/ipsw.tar.gz/' | sha256sum -c; else echo "no checksums file"; fi
tar xzf ipsw.tar.gz
cp ipsw $B/ipsw
export PATH=$B:$PATH
7z i | grep -m1 "7-Zip"
ipsw version
