# Discord Phoenix for MustardOS

Runs Discord Phoenix, Discord's new native (Rust) desktop client, on MustardOS (muOS) handhelds, with
gamepad controls and an on-screen keyboard. Built for the Anbernic RG35XX H (H700, 1 GiB) and tested
in [mustardos-emu](https://github.com/mja00/mustardos-emu).

> [!WARNING]
> This project was written almost entirely by AI and is shared as is. Don't expect support: issues
> and requests may go unanswered, and it can break whenever Discord changes Phoenix.

The package holds no Discord code. On first launch the app downloads the latest Linux arm64 Phoenix
build from Discord's servers, checks it against the SHA-256 in Discord's manifest, and removes the
Phoenix access gate on the device, the same patch as
[DiscordPhoenixPatcher](https://github.com/Vendicated/DiscordPhoenixPatcher) (it also shows the
Experiments page in Settings). Later launches check for a newer build first.

## Install

1. Download `DiscordPhoenix.muxapp` from the [latest release](https://github.com/mja00/muos-discord-phoenix/releases/latest)
   or build it (below).
2. Copy it to `ARCHIVE/` on the SD card and install it from **Applications > Archive Manager**.
3. Connect to Wi-Fi and open **Applications > Discord Phoenix**. The first launch downloads about
   320 MB and needs about 900 MB free on the card.
4. Log in with the QR code using the Discord mobile app, or type your email and password with
   the on-screen keyboard.

## Controls

| Button | Action | With the keyboard open |
| --- | --- | --- |
| Left stick | move the pointer (L3 held: slow) | move the pointer |
| A | left click (hold to drag) | type the selected key |
| B | Escape | Backspace |
| X | open the keyboard | close the keyboard |
| Y | right click | Space |
| D-pad | arrow keys | select a key |
| Right stick | scroll | scroll |
| L1 / R1 | Page Up / Page Down | Shift / symbols |
| L2 / R2 | previous / next channel (Alt+Up / Alt+Down) | same |
| Select | quick switcher (Ctrl+K) | same |
| Start | Enter (send) | Enter |
| R3 | middle click | middle click |
| Menu (press and release alone), or Select + Start | quit | quit |

The window shrinks while the keyboard is open so the message box stays visible. Closing
Discord's window also quits.

## Settings

`settings.sh` in the app folder (`MUOS/application/Discord Phoenix/`):

| Setting | Default | Meaning |
| --- | --- | --- |
| `SCALE` | `0.75` | interface scale; 1 is desktop size |
| `UPDATE` | `1` | check for a newer Phoenix build on every launch |
| `EXPERIMENTS` | `1` | show Settings > Experiments |
| `LOG_LEVEL` | `warn` | Phoenix log level; logs go to `data/logs/` |
| `VIDEO_SIZE` | `640` | size the video engine shrinks videos to while decoding |

Phoenix's development channel is the only one with Linux arm64 builds, and its builds expire after
a few weeks, so leave `UPDATE` on.

Your login token is stored unencrypted in `data/home` on the SD card, because muOS has no
system keychain (Phoenix runs with `--secrets file`). Anyone with the card can use your account;
delete `data/home` to log out for good.

## How it works

```mermaid
flowchart LR
  pad[muOS-Keys gamepad] --> bridge[phoenix-bridge]
  bridge -->|XTest pointer, keys, scroll| xvfb[Xvfb :7]
  phoenix[Phoenix host<br/>wgpu on lavapipe] -->|X11| xvfb
  xvfb -->|-fbdir screen file| bridge
  bridge -->|blit on XDamage| fb[/dev/fb0/]
```

- muOS has no X11, Wayland or Vulkan, and Phoenix needs both a window system and a GPU API. The
  app bundles Xvfb and Mesa's lavapipe (software Vulkan) from Debian 13 arm64, plus the libraries
  Phoenix and its CEF module need that muOS lacks (`runtime/`).
- Videos play through the bundled GStreamer. Phoenix wants gst-libav only for AAC audio, so the
  build compiles a small FFmpeg (AAC, MP3, Opus, Vorbis, FLAC, H.264, HEVC, VP8, VP9 decoders) and
  gst-libav against it instead of shipping Debian's full FFmpeg. Their LGPL licenses are in
  `runtime/licenses/`.
- H.264 decodes on the H700's video engine. Phoenix only takes the GStreamer hardware decoders it
  knows by name (its own OpenH264 manages about 6 fps at 1080p on the CPU), so
  `runtime/lib/gstreamer-1.0/libgstv4l2codecs.so` (`src/cedardec.c`) registers the engine as
  `v4l2slh264dec`. It drives the engine through Allwinner's libcedarc, built in the Docker image
  from [CalvinXu17/libcedarc](https://github.com/CalvinXu17/libcedarc) (`docker/build-cedar.sh`),
  whose `libVE.so` comes from Allwinner's Android SDK, the only build that knows the H700's engine.
  The engine scales pictures down to about the screen's size while decoding (1080p arrives as
  960x540; `VIDEO_SIZE` in `settings.sh` changes the target), and decodes 1080p60 at about
  110 fps. Phoenix then plays video through GStreamer's own player, with sound through
  muOS's PipeWire.
- `bin/phoenix-preload.so` (`src/preload.c`) is preloaded into Phoenix. muOS runs apps as root,
  which Chromium (CEF, the engine activities use) refuses with its sandbox on, so it turns CEF's
  sandbox off. It also retries the shared-memory calls Phoenix uses for its OpenH264 decoder
  without the flags the 4.9 kernel doesn't know. Chromium's profile lock is a symlink, which exFAT
  can't hold, so CEF's folder is kept in `/root/.local/share/discord-phoenix-cef` on the root
  filesystem and mounted into `data/home` while Phoenix runs.
- `phoenix-bridge` (`src/bridge.c`) is the window manager (every window fills the screen), copies
  Xvfb's screen to the framebuffer when X reports damage, draws the pointer, turns muOS-Keys
  events into XTest input, and draws the on-screen keyboard as an X window.
- `bin/phoenix_update.py` downloads and installs Phoenix; `bin/phoenix_patch.py` is a Python port
  of DiscordPhoenixPatcher's arm64 gate and Experiments patches, with the instruction scan in C
  (`src/refscan.c`, `bin/phoenix-refscan`) because Python takes minutes on the device.
- `bin/phoenix.sh` ties it together and cleans up when either Phoenix or the bridge exits.

## Build

Needs Docker and Python 3.

```sh
scripts/build.sh                 # dist/DiscordPhoenix.muxapp (~82 MB)
scripts/build.sh --fresh-runtime # also refetch the Debian runtime
```

The runtime closure (`scripts/fetch_runtime.py`) starts from the packages Phoenix needs and drops
libraries muOS provides (glibc, ALSA, PulseAudio); the Docker image also builds the small FFmpeg,
gst-libav and libcedarc the package bundles. Xvfb has `/usr/bin` (where it runs `xkbcomp`)
compiled in; the build rewrites it to `/tmp/pxb`, which `phoenix.sh` links to the bundled copy.

GitHub Actions builds the package on every push (download it from the run's artifacts) and
publishes it as a release when a `v*` tag is pushed.

### Testing in the emulator

```sh
cp dist/DiscordPhoenix.muxapp ../mustardos-emu/share/
../mustardos-emu/scripts/guest-sh.py 'cp /mnt/host/DiscordPhoenix.muxapp /mnt/mmc/ARCHIVE/'
```

Then install it from Archive Manager and launch it. Emulator keys: left stick I/J/K/L, A = X,
B = Z, X = S, Y = A, Menu = Esc. Logs are in `data/logs/` in the app folder. mustardos-emu
currently swaps X and Y (S sends the code muOS uses for Y), so the keyboard opens with A there.

## Limits

- Everything renders on the CPU. In the emulator Phoenix reaches its login screen in about 6 s and
  uses about 320 MB of RAM there; an activity adds about 350 MB more (Wordle left about 350 MB of
  the emulator's 1 GiB free). Real H700 speed and memory use after login are unmeasured.
- Activities run with Chromium's sandbox off (see above), so an activity's web page is not
  isolated from the rest of the device. On the RG35XX H they don't start yet: Phoenix wants a
  sandbox the 4.9 kernel can't provide (no user namespaces), and refuses to start CEF without it.
- libcedarc has no license: its sources and libraries are Allwinner's ("All rights reserved"),
  shared on GitHub by others. The package bundles them as built.
- No voice or video calls in practice: there is no microphone and the CPU is busy rendering.
- The framebuffer copy assumes a landscape panel that muOS does not rotate.
- Links that would open a browser do nothing.
