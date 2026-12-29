# Corporal Jackie for LG TVs (webOS edition)

Torrents on an LG TV with **no computer**: the TV runs its own torrent engine.

LG's web apps can't open the connections BitTorrent needs (no raw sockets,
and WebRTC is for LG partners only). Apps installed through **Developer Mode**
(or the Homebrew Channel) may bring native programs, though. This edition is
the [corporal-jackie-tv](https://github.com/tomervered/corporal-jackie-tv)
web app plus:

- **`cj-engine`**: a native torrent engine (C++17, [libtorrent](https://libtorrent.org) 2.0)
  built for the TV's ARM chip. It listens on `127.0.0.1:11470` only and speaks the
  Stremio streaming-server API, so the app plays a torrent as a normal video, with seeking.
- **A webOS service** (`service/`, Node): starts the engine when the app opens and stops it,
  and deletes what it fetched, when the app closes.

```
 TV remote ─▶ web app (corporal-jackie-tv) ──luna://…engine/start──▶ service ──spawns──▶ cj-engine
                     │                                                               │
                     └──── <video src="http://127.0.0.1:11470/{infoHash}/{file}"> ◀──┘── peers
```

Upload to peers is **off** until turned on in Settings, the same as the desktop
app: the engine chokes every peer and answers no piece request (`engine/UploadGuard.h`,
from the desktop engine). Torrents are off until **Play torrents** is turned on.
Only play media you have the rights to.

## Install on your TV

1. On the TV, install **Developer Mode** from the LG Content Store, sign in with an
   LG developer account and turn Dev Mode on. (Dev Mode lasts 1000 hours; press
   *Extend* in the app before then. The Homebrew Channel, on a rooted TV, has no limit.)
2. On a computer on the same network:
   ```
   npx -p @webos-tools/cli ares-setup-device     # the TV's IP, port 9922, passphrase from Dev Mode
   npx -p @webos-tools/cli ares-install -d tv com.corporaljackie.tv_0.1.0_all.ipk
   ```
3. Open Corporal Jackie, then Settings › Streaming › Play torrents.

The package replaces the plain web app of the same id (`com.corporaljackie.tv`).

## Build

Needs Linux, CMake, Ninja, Node 18+ and a checkout of corporal-jackie-tv
next to this one (`npm install` done there).

```
# the webOS cross toolchain (gcc 16, glibc 2.12 sysroot): download
# arm-webos-linux-gnueabi_sdk-buildroot from https://github.com/openlgtv/buildroot-nc4/releases
# (built and tested with 2026.11-webos), unpack it, then:
./arm-webos-linux-gnueabi_sdk-buildroot/relocate-sdk.sh
export WEBOS_SDK=$PWD/arm-webos-linux-gnueabi_sdk-buildroot

scripts/package.sh    # dist/com.corporaljackie.tv_<version>_all.ipk
```

The engine is one 7 MB file. It needs only the C library of the TV (glibc
2.12 symbols or older): libstdc++, OpenSSL and libatomic are linked in, since
older TVs carry older ones.

## Test

```
scripts/build-libtorrent.sh host
cmake -S . -B build/host -G Ninja -DCMAKE_PREFIX_PATH=$PWD/build/libtorrent-host/install
ninja -C build/host && build/host/engine-tests
CJ_ENGINE=build/host/cj-engine node --test tests/service.test.mjs
```

`engine-tests` seeds a made-up 6 MB video from a second libtorrent session on
127.0.0.1, streams it through the engine's HTTP server (middle range, whole
file, last bytes, HEAD, a bad range, stats, the upload switch) and checks every
byte. The same tests run on the **ARM build** under `qemu-arm` (built static,
because qemu can't start the SDK's old dynamic loader; the TV can):

```
cmake -S . -B build/arm -G Ninja -DCMAKE_TOOLCHAIN_FILE=$WEBOS_SDK/share/buildroot/toolchainfile.cmake \
  -DCMAKE_PREFIX_PATH=$PWD/build/libtorrent-arm/install -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH
ninja -C build/arm && qemu-arm build/arm/engine-tests
```

`service.test.mjs` runs the service with a stand-in for LG's `webos-service`
module: start (subscribed), a second caller, both leave, the engine stops.
The web app's side (it asks the service, then sends torrents to the engine) is
in corporal-jackie-tv's smoke test.

## Engine API

| Request | Answer |
| --- | --- |
| `GET`/`HEAD /{infoHash}/{fileIdx or -1}?tr=…&f=…` | The file's bytes, with `Range`. `-1`: the biggest video whose path holds every `f` |
| `GET /{infoHash}/{fileIdx}/stats.json` | peers, downloadSpeed, streamName, streamLen… |
| `GET /settings`, `POST /settings?upload=0\|1` | The upload switch |
| `GET /health` | `ok` |

The engine asks for the pieces just past what the player reads first (24 MB
read-ahead, with piece deadlines), keeps fetching the rest of the file, and
removes a torrent with its files 5 minutes after the last read.

## Not tested yet on a real TV

Built and tested on a computer and under ARM emulation only. To check on a TV:
that Dev Mode lets the service start `cj-engine` (webosbrew apps do the same),
where the service may write (it tries `/media/developer/temp`, then the app's
folder), and which video formats the TV plays from `127.0.0.1`.

## Plan

1. **Engine + service + web UI** (this): torrents on the TV through the web app. ✔ built
2. **Storage cap**: the TV has a few GB free; drop pieces already watched so a
   long film fits (today a stream needs free space for the whole file).
3. **Native player** (SDL2 + the TV's own media pipeline, NDL directmedia or
   GStreamer, like Moonlight for webOS): more formats, audio track choice,
   subtitles drawn by the app.
4. **Native interface** (SDL2 + LVGL), if the web UI is too slow on older TVs.

## License

GPL-3.0-only, like Corporal Jackie. libtorrent is BSD-licensed; OpenSSL is
Apache-2.0.
