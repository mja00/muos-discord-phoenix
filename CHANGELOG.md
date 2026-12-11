# Changelog

## [0.1.3] - 2026-12-11

### Added

- H.264 videos decode on the H700's video engine, through Allwinner's libcedarc. 1080p videos play
  smoothly instead of at a few frames per second. The engine scales them to about the screen's size;
  `VIDEO_SIZE` in `settings.sh` changes that.

### Fixed

- Videos play on the RG35XX H's 4.9 kernel. Phoenix's OpenH264 decoder failed to start there
  ("failed to open shared memory").
- Video sound reaches the speaker: the launcher points apps at muOS's PipeWire.
- The on-screen keyboard no longer flickers when moving between keys.

### Known issues

- Activities still don't start on the RG35XX H; Phoenix wants a sandbox its kernel can't provide.

## [0.1.2] - 2026-12-10

### Fixed

- Videos play. The package now bundles GStreamer, plus a small FFmpeg and gst-libav for AAC audio.
  Their LGPL licenses are in `runtime/licenses/`.
- Activities start. muOS runs apps as root, so CEF (the web engine activities use) now runs with
  its sandbox off. Its profile folder is kept on the root filesystem
  (`/root/.local/share/discord-phoenix-cef`), because the SD card's exFAT can't hold Chromium's
  profile lock.

### Changed

- The package is about 82 MB, up from 70 MB.
- Activities run with Chromium's sandbox off, so an activity's page is not isolated from the
  rest of the device.

## [0.1.1] - 2026-12-10

### Fixed

- X opens the keyboard and Y right-clicks on real devices. They were swapped.

## [0.1.0] - 2026-12-10

### Added

- First release: runs Discord Phoenix on MustardOS. On first launch it downloads the latest Linux
  arm64 build from Discord, checks it, and removes the access gate on the device.
- Gamepad controls, an on-screen keyboard, and settings in `settings.sh`.
- GitHub Actions builds the package on every push and publishes `v*` tags as releases.

[0.1.3]: https://github.com/mja00/muos-discord-phoenix/compare/v0.1.2...v0.1.3
[0.1.2]: https://github.com/mja00/muos-discord-phoenix/compare/v0.1.1...v0.1.2
[0.1.1]: https://github.com/mja00/muos-discord-phoenix/compare/v0.1.0...v0.1.1
[0.1.0]: https://github.com/mja00/muos-discord-phoenix/releases/tag/v0.1.0
