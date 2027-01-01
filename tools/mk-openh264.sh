#!/bin/bash
# Build Cisco's openh264 (BSD 2-clause), its encoder alone, for userland/src/avc_encoder.c: the H.264 encoder iOS lacks here.
# The iPhone's are its hardware's, and H264SW.videocodec has a decoder only: its VCPAVCRegisterEncoder is an empty function.
# The sources are fetched (a pinned release), nothing of them is in the repository.
#
#   tools/mk-openh264.sh         for iOS, with the cross compiler of the kernel: xnu-deps/build/openh264/out/libopenh264.a
#   HOST=1 tools/mk-openh264.sh  for this machine, without assembly, for devices/redmi-k40/tools/test-avc.py: .../host/libopenh264.a
#
# OPENH264_ARCHIVE_DIR: a directory that may have the archive already (CI's download cache).
set -e
VERSION=2.7.0
SHA256=5178775c8b440073e70920e97d195efff721c0e56d0a78cc82c919e95d54924d
ROOT=$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)
B=${OPENH264_BUILD:-$ROOT/xnu-deps/build/openh264}
S=$B/openh264-$VERSION
mkdir -p "$B"
if [ ! -f "$S/.unpacked" ]; then
	cd "$B"
	[ -s openh264-$VERSION.tar.gz ] ||
		{ [ -n "$OPENH264_ARCHIVE_DIR" ] && cp "$OPENH264_ARCHIVE_DIR/openh264-$VERSION.tar.gz" . 2>/dev/null; } ||
		curl -sSL --fail --retry 5 --retry-delay 15 --retry-all-errors -o openh264-$VERSION.tar.gz \
			https://github.com/cisco/openh264/archive/refs/tags/v$VERSION.tar.gz ||
		{ echo "mk-openh264.sh: openh264-$VERSION.tar.gz could not be downloaded"; exit 1; }
	echo "$SHA256  openh264-$VERSION.tar.gz" | sha256sum -c --quiet
	rm -rf "$S"
	tar xzf openh264-$VERSION.tar.gz openh264-$VERSION/codec openh264-$VERSION/LICENSE
	touch "$S/.unpacked"
fi
C=$S/codec
INCLUDES="-I$C/api/wels -I$C/common/inc -I$C/encoder/core/inc -I$C/encoder/plus/inc -I$C/processing/interface -I$C/processing/src/common
	-I$C/processing/src/adaptivequantization -I$C/processing/src/downsample -I$C/processing/src/scrolldetection -I$C/processing/src/vaacalc"
# its own lists (targets.mk): the encoder with what it shares and its picture processing; no decoder
SOURCES=$(cd "$C" && ls common/src/*.cpp encoder/core/src/*.cpp encoder/plus/src/welsEncoderExt.cpp processing/src/*/*.cpp)
FLAGS="-O3 -fno-strict-aliasing -fvisibility=hidden -Wall -Wno-unused-parameter -DNDEBUG"
if [ "${HOST:-}" = 1 ]; then
	OUT=$B/host
	CXX=${CXX:-c++} AR=${AR:-ar}
	FLAGS="$FLAGS -fPIC ${HOST_FLAGS:-}"
else
	source "$ROOT/xnu-env.sh"
	OUT=$B/out
	CXX="$ROOT/xnu-deps/host/bin/xnu-clang++ -arch arm64 -isysroot $THEOS/sdks/iPhoneOS16.5.sdk -miphoneos-version-min=14.0"
	AR=llvm-ar
	FLAGS="$FLAGS -DHAVE_NEON_AARCH64 -DAPPLE_IOS"
	INCLUDES="$INCLUDES -I$C/common/arm64"
	SOURCES="$SOURCES $(cd "$C" && ls common/arm64/*_neon.S encoder/core/arm64/*.S processing/src/arm64/*.S)"
fi
STAMP="$VERSION $(sha256sum < "$(readlink -f "${BASH_SOURCE[0]}")" | cut -d' ' -f1)"
[ "$(cat "$OUT/built-from" 2>/dev/null)" = "$STAMP" ] && [ -s "$OUT/libopenh264.a" ] && exit 0
rm -rf "$OUT"
mkdir -p "$OUT/o"
INCLUDES=$(echo $INCLUDES)        # (on one line: each command below is one)
for f in $SOURCES; do
	o=$OUT/o/$(echo "${f%.*}" | tr / _).o
	echo "$CXX $([ "${f##*.}" = cpp ] && echo -std=gnu++14) $FLAGS $INCLUDES -c $C/$f -o $o"
done | xargs -d '\n' -P "$(nproc | awk '{print ($1 > 8) ? 8 : $1}')" -I{} sh -c '{}'
$AR rcs "$OUT/libopenh264.a" "$OUT"/o/*.o
cp "$S/LICENSE" "$OUT/LICENSE.openh264"
echo "$STAMP" > "$OUT/built-from"
echo "mk-openh264.sh: $OUT/libopenh264.a, $(stat -c %s "$OUT/libopenh264.a") bytes"