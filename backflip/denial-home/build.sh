#!/bin/sh
# Build glasshome for the Backflip (ARMv6 soft-float, raw fbdev, a130 GLES1).
# Needs the adreno130-mesa tree next to backflip/ (the default MESA path).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
MESA=${MESA:-$HERE/../../adreno130-mesa}
T=${CROSS:-/run/media/brewmasters/codestuff/blmobile/toolchain/prefix/gcc-13-musl-armv6/bin/arm-linux-musleabi-}

# build.sh can be called from anywhere; keep object output beside the source by default.
OBJ=${OBJ:-$HERE/out}
mkdir -p "$OBJ"
KINC=${KINC:-$HERE/../../dream-mainline/build-dream/usr/include}
F="-D_GNU_SOURCE -march=armv6 -mfloat-abi=soft -marm -O2 -I$MESA/mesa-src/work/include -I$KINC -I$HERE"
${T}gcc $F -c "$HERE/glasshome.c" -o "$OBJ/glasshome.o"
${T}gcc $F -c "$MESA/egl/egl-a130.c" -o "$OBJ/egl-a130.o"
${T}gcc $F -c "$MESA/tools/mesa-compat-armv6.c" -o "$OBJ/compat.o"
${T}g++ -static -o "$OBJ/glasshome" "$OBJ/glasshome.o" "$OBJ/egl-a130.o" \
	"$OBJ/compat.o" "$MESA/mesa-src/build-arm/src/gallium/targets/osmesa/libOSMesa.a" \
	-lpthread -lm
${T}strip -o "$OBJ/glasshome" "$OBJ/glasshome"
echo "built $OBJ/glasshome"

# rawfb: the same UI rasterised in software straight into /dev/fb0
${T}gcc $F -c "$HERE/rawfb_gl.c" -o "$OBJ/rawfb.o"
${T}gcc -static -o "$OBJ/glasshome-rawfb" "$OBJ/glasshome.o" "$OBJ/rawfb.o" -lm
${T}strip -o "$OBJ/glasshome-rawfb" "$OBJ/glasshome-rawfb"
echo "built $OBJ/glasshome-rawfb"
