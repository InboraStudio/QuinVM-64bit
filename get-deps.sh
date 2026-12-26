#!/bin/bash
# get-deps.sh -- the development packages QuinVM needs, unpacked into quinvm/.deps without installing anything.
# With the packages installed through apt this is not needed. Delete .deps to undo it.
set -e
cd "$(dirname "$0")"
P="qt6-base-dev qt6-base-private-dev qt6-declarative-dev qt6-wayland-dev qt6-wayland-dev-tools libvirglrenderer-dev
   libslirp-dev liblz4-dev libepoxy-dev libwayland-dev wayland-protocols qml6-module-qtquick-controls qml6-module-qtquick-layouts
   qml6-module-qtquick-window"
mkdir -p .deps/debs .deps/root
# What apt would install on this PC, by name and version; apt-get download checks each against Ubuntu's signed list.
apt-get install -s $P | awk '/^Inst/{v=$3; gsub(/[(]/,"",v); print $2"="v}' > .deps/list
(cd .deps/debs && xargs -r apt-get download < ../list)
for d in .deps/debs/*.deb; do dpkg-deb -x "$d" .deps/root; done
# The .so links of the -dev packages point at libraries that are installed on the PC itself.
L=.deps/root/usr/lib/x86_64-linux-gnu
find $L -maxdepth 1 -xtype l | while read -r l; do
    t=$(readlink "$l"); s=/usr/lib/x86_64-linux-gnu/$(basename "$t")
    if [ -e "$s" ]; then ln -sf "$s" "$L/$(basename "$t")"; fi
done
# Qt's CMake files ask for the libraries under their full version as well.
for s in /usr/lib/x86_64-linux-gnu/libQt6*.so.*; do
    if [ ! -e "$L/$(basename "$s")" ]; then ln -s "$s" "$L/$(basename "$s")"; fi
done
echo "unpacked $(ls .deps/debs | wc -l) packages"
find $L -maxdepth 1 -xtype l
