#!/bin/sh
# HELP: Discord Phoenix, Discord's native desktop client, with gamepad controls and an on-screen keyboard
# ICON: discord
# GRID: Discord

. /opt/muos/script/var/retro.sh

SETUP_APP "DiscordDevelopment" ""

APP_DIR="$1"
cd "$APP_DIR" || exit 1
exec ./bin/phoenix.sh
