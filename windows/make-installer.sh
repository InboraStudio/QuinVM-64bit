#!/bin/bash
# make-installer.sh -- QuinVM-Setup.exe in build-win, from a finished build-win. On Windows build.sh runs it.
set -e
cd "$(dirname "$0")/.."
rm -rf build-win/app
python3 -I windows/collect.py build-win build-win/app
V=$(sed -n 's/.*"ProductVersion", "\(.*\)"/\1/p' windows/quinvm.rc)
if [ -n "$QUINVM_CLANG64" ]; then
    makensis -V2 -NOCD "-DAPP=$(cygpath -w "$PWD/build-win/app")" "-DOUT=$(cygpath -w "$PWD/build-win/QuinVM-Setup.exe")" "-DVERSION=$V" windows/quinvm.nsi
else
    N="$PWD/.deps/win/nsis/usr"
    NSISDIR="$N/share/nsis" "$N/bin/makensis" -V2 -NOCD "-DAPP=$PWD/build-win/app" "-DOUT=$PWD/build-win/QuinVM-Setup.exe" "-DVERSION=$V" windows/quinvm.nsi
fi
ls -la build-win/QuinVM-Setup.exe
