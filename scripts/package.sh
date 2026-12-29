#!/bin/sh
# Builds the webOS edition: the corporal-jackie-tv web app, this repo's
# webOS service and the torrent engine for the TV, in one .ipk.
#   WEBOS_SDK=/path/to/sdk scripts/package.sh
# CJ_TV_DIR: the corporal-jackie-tv checkout (default: ../corporal-jackie-tv).
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
: "${WEBOS_SDK:?set WEBOS_SDK to the webOS SDK folder}"
tv=${CJ_TV_DIR:-$root/../corporal-jackie-tv}
[ -f "$tv/package.json" ] || { echo "corporal-jackie-tv not found at $tv (set CJ_TV_DIR)"; exit 1; }
lt="$root/build/libtorrent-arm/install"
[ -d "$lt" ] || "$root/scripts/build-libtorrent.sh" arm

# 1. The engine, for the TV.
cmake -S "$root" -B "$root/build/arm" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$WEBOS_SDK/share/buildroot/toolchainfile.cmake" \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$lt" -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH -DCJ_TESTS=OFF
ninja -C "$root/build/arm" cj-engine

# 2. The web app.
(cd "$tv" && npm run build)

# 3. Stage and pack.
dist="$root/dist"
rm -rf "$dist/app" "$dist/service"
mkdir -p "$dist"
cp -R "$tv/dist/web" "$dist/app"
rm -f "$dist/app/webtorrent.min.js" "$dist/app/wt-sw.js" # LG has no WebRTC for apps like this
cp "$tv/assets/icon-80.png" "$tv/assets/icon-130.png" "$tv/assets/splash.png" "$dist/app/"
version=$(node -p "require('$root/service/package.json').version")
node -e "
const fs = require('fs');
const a = JSON.parse(fs.readFileSync('$tv/platforms/webos/appinfo.json', 'utf8'));
a.version = '$version';
fs.writeFileSync('$dist/app/appinfo.json', JSON.stringify(a, null, 2));
"
cp -R "$root/service" "$dist/service"
cp "$root/build/arm/cj-engine" "$dist/service/cj-engine"
chmod 755 "$dist/service/cj-engine"
ares=${ARES_PACKAGE:-$tv/node_modules/.bin/ares-package}
"$ares" --no-minify -o "$dist" "$dist/app" "$dist/service"
ls -la "$dist"/*.ipk
