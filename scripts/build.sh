#!/bin/sh
# Builds dist/DiscordPhoenix.muxapp. Usage: scripts/build.sh [--fresh-runtime]
#
# Discord's own files are not part of the package: the app downloads Phoenix on the device.
set -eu
ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
IMAGE=muos-discord-phoenix-build
APP_NAME="Discord Phoenix"

[ "${1-}" = --fresh-runtime ] && rm -rf "$ROOT/build/runtime"
docker build -q -t "$IMAGE" "$ROOT/docker" >/dev/null

docker run --rm -v "$ROOT:/src" -w /src -e HOST_UID="$(id -u)" -e HOST_GID="$(id -g)" "$IMAGE" sh -euc '
	[ -d build/runtime ] || python3 scripts/fetch_runtime.py build/runtime
	mkdir -p build/bin build/cedar/gstreamer-1.0
	CFLAGS="-O2 -Wall -Wextra -Werror"
	aarch64-linux-gnu-gcc $CFLAGS -o build/bin/phoenix-refscan src/refscan.c
	aarch64-linux-gnu-gcc $CFLAGS -o build/bin/phoenix-bridge src/bridge.c -lXtst -lXdamage -lX11 -lm
	aarch64-linux-gnu-gcc $CFLAGS -shared -fPIC -o build/bin/phoenix-preload.so src/preload.c
	# The H.264 decoder on the video engine; GStreamer finds a plugin by its file name (libgst<name>.so).
	GST=$(PKG_CONFIG_LIBDIR=/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig pkg-config --cflags --libs gstreamer-video-1.0)
	aarch64-linux-gnu-gcc $CFLAGS -shared -fPIC -o build/cedar/gstreamer-1.0/libgstv4l2codecs.so src/cedardec.c \
		-I/opt/cedar/include $GST -L/opt/cedar/lib -lvdecoder -lMemAdapter -Wl,--allow-shlib-undefined
	cp /opt/cedar/lib/*.so build/cedar/
	aarch64-linux-gnu-strip build/bin/phoenix-refscan build/bin/phoenix-bridge build/bin/phoenix-preload.so \
		build/cedar/gstreamer-1.0/libgstv4l2codecs.so
	chown -R "$HOST_UID:$HOST_GID" build
'

STAGE="$ROOT/build/stage/$APP_NAME"
rm -rf "$ROOT/build/stage"
mkdir -p "$STAGE"
cp -r "$ROOT/app/." "$STAGE/"
find "$STAGE" -name __pycache__ -prune -exec rm -rf {} +
cp "$ROOT/build/bin/phoenix-bridge" "$ROOT/build/bin/phoenix-refscan" "$ROOT/build/bin/phoenix-preload.so" "$STAGE/bin/"
cp -r "$ROOT/build/runtime" "$STAGE/runtime"
cp "$ROOT"/build/cedar/*.so "$STAGE/runtime/lib/"
cp "$ROOT"/build/cedar/gstreamer-1.0/*.so "$STAGE/runtime/lib/gstreamer-1.0/"
cp "$ROOT/LICENSE" "$STAGE/LICENSE.txt"

mkdir -p "$ROOT/dist"
python3 "$ROOT/scripts/package.py" "$ROOT/build/stage" "$ROOT/dist/DiscordPhoenix.muxapp"
