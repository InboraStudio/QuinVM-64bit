#!/bin/bash
# get-deps-windows.sh -- what is needed on Linux to build QuinVM for Windows, unpacked into quinvm/.deps/win without
# installing anything. Every file is checked against the checksum its project publishes. Delete .deps/win to undo it.
set -e
cd "$(dirname "$0")"
mkdir -p .deps/win/files
cd .deps/win
# The compiler: LLVM with the headers and import libraries of Windows.
C=llvm-mingw-20261215-ucrt-ubuntu-22.04-x86_64
SUM=7f4e94c4c3a22644d55d161c15c3c0cb4aae2373a83af87e460bb8c0af7058be
if [ ! -x compiler/bin/x86_64-w64-mingw32-clang++ ]; then
    [ -f files/$C.tar.xz ] || curl -fL --progress-bar -o files/$C.tar.xz https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$C.tar.xz
    echo "$SUM  files/$C.tar.xz" | sha256sum -c -
    mkdir -p compiler && tar -xJf files/$C.tar.xz -C compiler --strip-components 1
fi
# The libraries: MSYS2's packages for the same compiler, with everything they need.
python3 -I - <<'P'
import subprocess, tarfile, re, io, os, hashlib
R, B = 'https://repo.msys2.org/mingw/clang64/', 'mingw-w64-clang-x86_64-'
get = lambda u: subprocess.run(['curl', '-fsS', '-m', '900', u], capture_output=True, check=True).stdout
zstd = lambda b: subprocess.run(['zstd', '-dc'], input=b, capture_output=True, check=True).stdout
raw = get(R + 'clang64.db')
raw = zstd(raw) if raw[:4] == b'\x28\xb5\x2f\xfd' else __import__('gzip').decompress(raw)
have, gives = {}, {}
for m in (t := tarfile.open(fileobj=io.BytesIO(raw))):
    if not m.name.endswith('/desc'): continue
    s = t.extractfile(m).read().decode()
    f = lambda k: [x for x in (re.search('%' + k + r'%\n((?:[^\n%]+\n)*)', s) or ['', ''])[1].split('\n') if x]
    n = f('NAME')[0]
    have[n] = (f('FILENAME')[0], f('SHA256SUM')[0], f('DEPENDS'))
    for x in f('PROVIDES'): gives[re.split('[=<>]', x)[0]] = n
todo, seen = [B + w for w in ('qt6-base', 'virglrenderer', 'libslirp', 'libepoxy', 'lz4', 'zlib')], {}
while todo:
    n = re.split('[=<>]', todo.pop())[0]
    n = n if n in have else gives[n]
    if n not in seen: seen[n] = have[n]; todo += have[n][2]
os.makedirs('root', exist_ok=True)
for n, (file, sum, _) in sorted(seen.items()):
    p = 'files/' + file
    if not os.path.exists(p): open(p + '.part', 'wb').write(get(R + file.replace('~', '%7E'))); os.rename(p + '.part', p)
    if hashlib.sha256(open(p, 'rb').read()).hexdigest() != sum: raise SystemExit(file + ': wrong checksum')
    tarfile.open(fileobj=io.BytesIO(zstd(open(p, 'rb').read()))).extractall('root', filter='data', members=None)
print(len(seen), 'packages')
P
# The program that makes the installer.
if [ ! -x nsis/usr/bin/makensis ]; then
    (cd files && apt-get download nsis nsis-common)
    for d in files/nsis*.deb; do dpkg-deb -x "$d" nsis; done
fi
du -sh .
