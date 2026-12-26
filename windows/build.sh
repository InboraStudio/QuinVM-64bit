#!/bin/bash
# build.sh -- QuinVM on Windows itself, in MSYS2's CLANG64 shell. "Build on Windows.bat" opens that and runs this.
# It fetches what is missing (pacman asks first), builds everything into build-win, and makes the installer.
set -e
cd "$(dirname "$0")/.."
if [ "$MSYSTEM" != CLANG64 ]; then echo "Open \"MSYS2 CLANG64\" from the Start menu, not one of the others."; exit 1; fi
P=mingw-w64-clang-x86_64
need=""
for p in clang lld llvm-tools cmake ninja python qt6-base virglrenderer libslirp libepoxy lz4 zlib nsis; do
    pacman -Q $P-$p >/dev/null 2>&1 || need="$need $P-$p"
done
if [ -n "$need" ]; then
    echo "These packages of MSYS2 are missing:"; printf '  %s\n' $need
    pacman -S --needed $need
fi
ROOT=$(cygpath -m /clang64)
cmake -G Ninja -S . -B build-win -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ "-DCMAKE_FIND_ROOT_PATH=$ROOT" "-DRCC=$ROOT/share/qt6/bin/rcc.exe"
cmake --build build-win
export QUINVM_CLANG64="$ROOT"
bash windows/make-installer.sh
echo
echo "Done. The program is in build-win/app, the installer is build-win/QuinVM-Setup.exe."
