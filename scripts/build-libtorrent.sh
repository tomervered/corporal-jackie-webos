#!/bin/sh
# Builds libtorrent 2.0 as a static library, for the TV (arm) or this
# computer (host), into build/libtorrent-<target>/install.
#   scripts/build-libtorrent.sh arm|host
# arm needs WEBOS_SDK: the unpacked webOS buildroot SDK
# (https://github.com/openlgtv/buildroot-nc4/releases), after its relocate-sdk.sh.
set -eu
target=${1:?arm or host}
root=$(cd "$(dirname "$0")/.." && pwd)
version=v2.0.11
src="$root/build/libtorrent-src"
out="$root/build/libtorrent-$target"
[ -d "$src" ] || git clone --depth 1 --branch "$version" --recurse-submodules https://github.com/arvidn/libtorrent.git "$src"
extra=""
if [ "$target" = arm ]; then
  : "${WEBOS_SDK:?set WEBOS_SDK to the webOS SDK folder}"
  extra="-DCMAKE_TOOLCHAIN_FILE=$WEBOS_SDK/share/buildroot/toolchainfile.cmake"
fi
cmake -S "$src" -B "$out/build" -G Ninja $extra -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=OFF -Ddeprecated-functions=OFF -Dencryption=ON \
  -DCMAKE_CXX_STANDARD=17 -DCMAKE_INSTALL_PREFIX="$out/install"
ninja -C "$out/build" install
echo "libtorrent ($target) in $out/install"
