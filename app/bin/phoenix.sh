#!/bin/sh
# Installs or updates Discord Phoenix, then runs it on a virtual X screen shown by phoenix-bridge.

APP_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd)
RT="$APP_DIR/runtime"
DATA="$APP_DIR/data"
PHOENIX="$APP_DIR/phoenix"
RUN=/tmp/discord-phoenix
X_DISPLAY=:7
MESSAGE_BIN=/opt/muos/frontend/muxmessage
MESSAGE_TEXT=/tmp/msg_livetext
MESSAGE_PROGRESS=/tmp/msg_progress

SCALE=0.75 UPDATE=1 EXPERIMENTS=1 LOG_LEVEL=warn VIDEO_SIZE=640
# shellcheck source=../settings.sh
[ -f "$APP_DIR/settings.sh" ] && . "$APP_DIR/settings.sh"

mkdir -p "$DATA/home" "$DATA/logs" "$RUN"
LOG="$DATA/logs/launcher.log"
: >"$LOG"

log() {
	printf '%s %s\n' "$(date '+%H:%M:%S')" "$*" >>"$LOG"
}

MESSAGE_PID=""
message_start() {
	[ -x "$MESSAGE_BIN" ] || return 0
	printf '%s\n' "$1" >"$MESSAGE_TEXT"
	"$MESSAGE_BIN" 0 "" -l "$MESSAGE_TEXT" >/dev/null 2>&1 &
	MESSAGE_PID=$!
}

message_stop() {
	[ -n "$MESSAGE_PID" ] && kill "$MESSAGE_PID" 2>/dev/null && wait "$MESSAGE_PID" 2>/dev/null
	MESSAGE_PID=""
	rm -f "$MESSAGE_TEXT" "$MESSAGE_PROGRESS"
}

# Shows an error on screen for a few seconds, then gives up.
fail() {
	log "error: $1"
	message_stop
	[ -x "$MESSAGE_BIN" ] && "$MESSAGE_BIN" 0 "$(printf '%s\n\n%s' "$1" "Details: $LOG")" -d 6 >/dev/null 2>&1
	exit 1
}

install_phoenix() {
	set -- --dir "$PHOENIX" --status-file "$MESSAGE_TEXT" --progress-file "$MESSAGE_PROGRESS"
	[ "$EXPERIMENTS" = 1 ] || set -- "$@" --no-experiments
	message_start "Checking for Discord Phoenix updates"
	python3 "$APP_DIR/bin/phoenix_update.py" "$@" >>"$LOG" 2>&1
	STATUS=$?
	message_stop
	return "$STATUS"
}

if [ ! -x "$PHOENIX/bin/DiscordDevelopment" ] || [ "$UPDATE" = 1 ]; then
	install_phoenix
	case $? in
		0) ;;
		2) fail "Discord Phoenix is not installed yet and Discord's server could not be reached. Connect to Wi-Fi and try again." ;;
		*) [ -x "$PHOENIX/bin/DiscordDevelopment" ] || fail "Discord Phoenix could not be installed." ;;
	esac
fi

[ -f /opt/muos/script/var/config.sh ] && . /opt/muos/script/var/config.sh
SCREEN_W=$(GET_VAR device mux/width 2>/dev/null)
SCREEN_H=$(GET_VAR device mux/height 2>/dev/null)
if [ -z "$SCREEN_W" ] || [ -z "$SCREEN_H" ]; then
	IFS=, read -r SCREEN_W SCREEN_H </sys/class/graphics/fb0/virtual_size
	SCREEN_H=$((SCREEN_H > SCREEN_W ? SCREEN_H / 2 : SCREEN_H))
fi

# Xvfb looks for xkbcomp in /tmp/pxb (patched in by scripts/fetch_runtime.py).
mkdir -p /tmp/pxb "$RUN/config/vulkan/icd.d" "$RUN/runtime" "$RUN/fb"
chmod 700 "$RUN/runtime"
ln -sf "$RT/bin/xkbcomp" /tmp/pxb/xkbcomp
# Phoenix hides drivers named *lvp* from its hardware pass and then loads lavapipe from a manifest
# with that name in its software pass; the second name lets the hardware pass see it as well.
ICD='{"file_format_version": "1.0.1", "ICD": {"library_path": "'"$RT"'/lib/libvulkan_lvp.so", "api_version": "1.4.305"}}'
printf '%s\n' "$ICD" >"$RUN/config/vulkan/icd.d/lvp_icd.aarch64.json"
printf '%s\n' "$ICD" >"$RUN/config/vulkan/icd.d/software_icd.aarch64.json"

PIDS=""
cleanup() {
	for PID in $PIDS; do kill -TERM "$PID" 2>/dev/null; done
	rm -f "/tmp/.X${X_DISPLAY#:}-lock" "/tmp/.X11-unix/X${X_DISPLAY#:}"
	[ -n "$CEF_DIR" ] && umount -l "$CEF_DIR" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 1' INT TERM HUP

# -nocursor: Xvfb would draw the X cursor into its screen file on top of the bridge's pointer.
rm -f "/tmp/.X${X_DISPLAY#:}-lock" "/tmp/.X11-unix/X${X_DISPLAY#:}"
LD_LIBRARY_PATH="$RT/lib" "$RT/bin/Xvfb" "$X_DISPLAY" -screen 0 "${SCREEN_W}x${SCREEN_H}x24" -fbdir "$RUN/fb" \
	-nolisten tcp -ac -nocursor -xkbdir "$RT/share/X11/xkb" -fp "$RT/share/fonts/dejavu,built-ins" \
	>"$DATA/logs/xvfb.log" 2>&1 &
XVFB_PID=$!
PIDS="$XVFB_PID"
WAITED=0
until [ -S "/tmp/.X11-unix/X${X_DISPLAY#:}" ] && [ -f "$RUN/fb/Xvfb_screen0" ]; do
	kill -0 "$XVFB_PID" 2>/dev/null || fail "The virtual display did not start."
	WAITED=$((WAITED + 1))
	[ "$WAITED" -gt 100 ] && fail "The virtual display did not start."
	sleep 0.1
done

export DISPLAY="$X_DISPLAY"
export LD_LIBRARY_PATH="$RT/lib"
export XKB_CONFIG_ROOT="$RT/share/X11/xkb"
export XDG_CONFIG_DIRS="$RUN/config"
export XDG_RUNTIME_DIR="$RUN/runtime"
# muOS's PipeWire socket is in /run, not in the XDG_RUNTIME_DIR above; ALSA's default device goes through
# it, so without this Phoenix and GStreamer can't open the speaker.
[ -S /run/pipewire-0 ] && export PIPEWIRE_RUNTIME_DIR=/run
export HOME="$DATA/home"
# muOS's SETUP_APP points XDG_CONFIG_HOME at /root/.config; keep everything in the app folder instead.
export XDG_CONFIG_HOME="$HOME/.config" XDG_DATA_HOME="$HOME/.local/share" XDG_STATE_HOME="$HOME/.local/state"
export XDG_CACHE_HOME="$HOME/.cache"
export GPUI_X11_SCALE_FACTOR="$SCALE"
export DISCORD_DESKTOP_LOG="$LOG_LEVEL"
# Video playback: only the bundled GStreamer plugins, with the registry cached in the app folder.
export GST_PLUGIN_SYSTEM_PATH_1_0="$RT/lib/gstreamer-1.0" GST_PLUGIN_SCANNER_1_0="$RT/libexec/gst-plugin-scanner"
export PHOENIX_VIDEO_MAX_SIZE="$VIDEO_SIZE"
unset GST_PLUGIN_PATH GST_PLUGIN_PATH_1_0

# Activities run in CEF, whose profile lock is a symlink; exFAT can't store one, so CEF's folder lives
# on the ext4 root filesystem and is mounted into the app folder while Phoenix runs.
CEF_DIR="$XDG_DATA_HOME/discord-phoenix/cef"
CEF_STORE=/root/.local/share/discord-phoenix-cef
mkdir -p "$CEF_DIR" "$CEF_STORE"
mountpoint -q "$CEF_DIR" || mount --bind "$CEF_STORE" "$CEF_DIR" || log "warning: could not mount $CEF_STORE for CEF"

"$APP_DIR/bin/phoenix-bridge" --xwd "$RUN/fb/Xvfb_screen0" --splash "Starting Discord Phoenix" \
	--font "-misc-dejavu sans-bold-r-normal--$((SCREEN_H / 30))-*-*-*-p-*-iso10646-1" >>"$LOG" 2>&1 &
BRIDGE_PID=$!
PIDS="$BRIDGE_PID $XVFB_PID"

log "starting Phoenix $(cat "$PHOENIX/.phoenix-version" 2>/dev/null) at ${SCREEN_W}x${SCREEN_H}, scale $SCALE"
# muOS has no Secret Service, so --secrets file keeps the login across launches (unencrypted).
# The preloaded shim (src/preload.c) turns CEF's sandbox off, which Chromium needs to run as root as
# muOS apps do, and works around kernel features the handheld's 4.9 kernel lacks. LD_PRELOAD splits
# on spaces, and the app folder has one, so the shim is loaded from $RUN.
cp "$APP_DIR/bin/phoenix-preload.so" "$RUN/phoenix-preload.so"
LD_PRELOAD="$RUN/phoenix-preload.so" \
	"$PHOENIX/bin/DiscordDevelopment" --secrets file --in-window-popups >"$DATA/logs/phoenix.log" 2>&1 &
PHOENIX_PID=$!
PIDS="$PHOENIX_PID $BRIDGE_PID $XVFB_PID"

# Whichever ends first ends the session: Phoenix exiting, or the bridge's quit buttons.
while kill -0 "$PHOENIX_PID" 2>/dev/null && kill -0 "$BRIDGE_PID" 2>/dev/null; do
	sleep 0.5
done
log "session ended"

# Give Phoenix time to flush its accounts and settings before the display goes away.
kill -TERM "$PHOENIX_PID" 2>/dev/null
WAITED=0
while kill -0 "$PHOENIX_PID" 2>/dev/null && [ "$WAITED" -lt 16 ]; do
	sleep 0.5
	WAITED=$((WAITED + 1))
done
kill -KILL "$PHOENIX_PID" 2>/dev/null
