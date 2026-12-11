# Cross toolchain for the native helpers and an apt that resolves Debian arm64 packages for the runtime.
FROM debian:trixie-slim
RUN dpkg --add-architecture arm64 && apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates curl xz-utils python3 binutils file make meson ninja-build pkgconf gcc libc6-dev \
      gcc-aarch64-linux-gnu libc6-dev-arm64-cross \
      libx11-dev:arm64 libxtst-dev:arm64 libxext-dev:arm64 libxdamage-dev:arm64 \
      libgstreamer1.0-dev:arm64 libgstreamer-plugins-base1.0-dev:arm64 \
    && rm -rf /var/lib/apt/lists/*

# Debian's gst-libav links the full FFmpeg (about 150 MB of codec libraries). Phoenix only needs its AAC
# decoder from it, so build gst-libav against an FFmpeg with a handful of audio and video decoders.
# Versions match Debian 13's GStreamer 1.26.2 and FFmpeg 7.1.
ARG FFMPEG=ffmpeg-7.1.3
ARG FFMPEG_SHA256=f0bf043299db9e3caacb435a712fc541fbb07df613c4b893e8b77e67baf3adbe
ARG GST_LIBAV=gst-libav-1.26.2
ARG GST_LIBAV_SHA256=2eceba9cae4c495bb4ea134c27f010356036f1fa1972db5f54833f5f6c9f8db0
WORKDIR /src
RUN curl -fsSLO "https://ffmpeg.org/releases/$FFMPEG.tar.xz" \
    && echo "$FFMPEG_SHA256  $FFMPEG.tar.xz" | sha256sum -c - \
    && tar -xf "$FFMPEG.tar.xz" && cd "$FFMPEG" \
    && ./configure --prefix=/opt/libav --enable-cross-compile --arch=aarch64 --target-os=linux \
      --cross-prefix=aarch64-linux-gnu- --enable-shared --disable-static --disable-programs --disable-doc \
      --disable-autodetect --disable-network --disable-avdevice --disable-swscale --disable-swresample \
      --disable-everything \
      --enable-decoder=aac,aac_latm,mp3,mp3float,opus,vorbis,flac,h264,hevc,vp8,vp9 \
      --enable-parser=aac,aac_latm,mpegaudio,opus,vorbis,flac,h264,hevc,vp8,vp9 \
    && make -j"$(nproc)" install \
    && install -Dm644 COPYING.LGPLv2.1 /opt/libav/licenses/ffmpeg-7.1.3-LGPL-2.1.txt \
    && cd .. && rm -rf "$FFMPEG" "$FFMPEG.tar.xz"
COPY meson-aarch64.ini /src/
RUN curl -fsSLO "https://gstreamer.freedesktop.org/src/gst-libav/$GST_LIBAV.tar.xz" \
    && echo "$GST_LIBAV_SHA256  $GST_LIBAV.tar.xz" | sha256sum -c - \
    && tar -xf "$GST_LIBAV.tar.xz" \
    && PKG_CONFIG_LIBDIR=/opt/libav/lib/pkgconfig:/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig \
      meson setup --cross-file meson-aarch64.ini -Ddoc=disabled -Dtests=disabled --buildtype=release \
      build-libav "$GST_LIBAV" \
    && ninja -C build-libav \
    && install -D build-libav/ext/libav/libgstlibav.so /opt/libav/gstreamer-1.0/libgstlibav.so \
    && install -Dm644 "$GST_LIBAV/COPYING" /opt/libav/licenses/gst-libav-1.26.2-LGPL-2.1.txt \
    && aarch64-linux-gnu-strip /opt/libav/gstreamer-1.0/libgstlibav.so /opt/libav/lib/lib*.so.* \
    && rm -rf build-libav "$GST_LIBAV" "$GST_LIBAV.tar.xz"

# Allwinner's libcedarc, which drives the H700's video engine for the H.264 decoder plugin.
ARG LIBCEDARC=e68d4a727085d02d4622d85b5234304349d4e448
ARG LIBCEDARC_SHA256=eb484b85912438517bc5a85949d5ae460f3581c1eb3c41c5db15cfd46f053c47
COPY build-cedar.sh drop-fini-array.py /src/
RUN curl -fsSL -o libcedarc.tar.gz "https://github.com/CalvinXu17/libcedarc/archive/$LIBCEDARC.tar.gz" \
    && echo "$LIBCEDARC_SHA256  libcedarc.tar.gz" | sha256sum -c - \
    && tar -xzf libcedarc.tar.gz \
    && sh /src/build-cedar.sh "/src/libcedarc-$LIBCEDARC" \
    && rm -rf "libcedarc-$LIBCEDARC" libcedarc.tar.gz
WORKDIR /
