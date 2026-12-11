#!/bin/sh
# Builds Allwinner's libcedarc (H.264 decoding on the H700's video engine) into /opt/cedar.
#
# CalvinXu17/libcedarc carries libVE.so from Allwinner's Android Q SDK rebuilt for glibc: the Linux
# builds of libVE don't know the H616/H700 video engine. The codec libraries are Allwinner's glibc
# builds; vdecoder, the memory adapter and the base library are compiled here from the same tree.
# shellcheck disable=SC2086 # CFLAGS, INC and LD are flag lists meant to split into words
set -eu
SRC=$1
OUT=/opt/cedar
mkdir -p "$OUT/lib" "$OUT/include"
cp "$SRC"/library/aarch64-linux-gnu/libVE.so "$SRC"/library/aarch64-linux-gnu/libcwrapper.so \
	"$SRC"/library/aarch64-linux-gnu/liblogwrapper.so \
	"$SRC"/library/toolchain-sunxi-aarch64-glibc/libvideoengine.so \
	"$SRC"/library/toolchain-sunxi-aarch64-glibc/libawh264.so "$OUT/lib/"
# The ELF conversion left libVE's destructors unrelocated, so they crash every process at exit.
python3 /src/drop-fini-array.py "$OUT/lib/libVE.so"

CC=aarch64-linux-gnu-gcc
# The H616 ("cupid") flags from the tree's config/cedarc_config.go, without AFBC, HDR and deinterlacing.
CFLAGS="-O2 -fPIC -D_GNU_SOURCE -w -DCONF_KERNEL_VERSION_4_9 -DCONF_USE_IOMMU -DCONF_KERN_BITWIDE=64 \
	-DCONFIG_VE_IPC_ENABLE -DGPU_ALIGN_STRIDE=32 -DCONF_IMG_GPU_USE_COMMON_STRUCT -DCONF_PIE_AND_NEWER -DCONF_Q_AND_NEWER"
INC="-I$SRC/include -I$SRC/base/include -I$SRC/base/cdcIniparser -I$SRC/vdecoder/include -I$SRC/vdecoder \
	-I$SRC/memory/include -I$SRC/memory/ionMemory"
LD="-L$OUT/lib -Wl,--no-undefined"
$CC $CFLAGS $INC -shared -o "$OUT/lib/libcdc_base.so" "$SRC"/base/*.c "$SRC"/base/cdcIniparser/*.c $LD -lpthread -lrt
$CC $CFLAGS $INC -shared -o "$OUT/lib/libMemAdapter.so" "$SRC"/memory/memoryAdapter.c \
	"$SRC"/memory/ionMemory/ionAlloc.c $LD -lcdc_base -lVE -lcwrapper -llogwrapper
$CC $CFLAGS $INC -shared -o "$OUT/lib/libvdecoder.so" "$SRC"/vdecoder/fbm.c "$SRC"/vdecoder/pixel_format.c \
	"$SRC"/vdecoder/vdecoder.c "$SRC"/vdecoder/sbm/*.c \
	$LD -lcdc_base -lMemAdapter -lVE -lvideoengine -lcwrapper -llogwrapper -ldl -lpthread
aarch64-linux-gnu-strip "$OUT"/lib/libcdc_base.so "$OUT"/lib/libMemAdapter.so "$OUT"/lib/libvdecoder.so
cp "$SRC"/include/*.h "$OUT/include/"
