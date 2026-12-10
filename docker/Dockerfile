# Cross toolchain for the native helpers and an apt that resolves Debian arm64 packages for the runtime.
FROM debian:trixie-slim
RUN dpkg --add-architecture arm64 && apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates python3 binutils file \
      gcc-aarch64-linux-gnu libc6-dev-arm64-cross \
      libx11-dev:arm64 libxtst-dev:arm64 libxext-dev:arm64 libxdamage-dev:arm64 \
    && rm -rf /var/lib/apt/lists/*
