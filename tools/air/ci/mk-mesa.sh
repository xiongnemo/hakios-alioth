#!/bin/bash
# The host (x86_64 Linux) Mesa of the Metal front-end's check, plain meson + ninja (no ccache):
#   mk-mesa.sh rel        build-rel: release air2nir of this tree (the corpus report, the NIR of every function)
#   mk-mesa.sh debug      build-debug: debug ir3_compiler (assertions on, NIR validated after every pass) -- AIR ->
#                         NIR -> Adreno a650 code with the ir3 patches the phone's Mesa has
#   mk-mesa.sh sp         build-sp: debugoptimized + assertions: libhakios.air.so (air_metal.c, the library the phone's
#                         Metal driver links) on SOFTPIPE and LLVMPIPE (RWA_SOFTWARE=1; GALLIUM_DRIVER picks one),
#                         air_metal_test, air_run, air2nir -- what tools/air/softpipesweep.sh and kernelref.py run on
#   mk-mesa.sh base REV   build-base: release air2nir of revision REV (its own tools/mesa/air-frontend.patch and
#                         tools/mesa/metal/air) -- the baseline the corpus report and the NIR are compared with
# One patched source tree (src) serves rel, debug and sp: every patch the phone's Metal Mesa takes for the front-end
# and ir3 (the list below), and one change of this check's own -- libhakios.air links driver_swrast (softpipe AND
# llvmpipe) instead of driver_softpipe, so that sw_screen_create can open llvmpipe for subgroup code, which TGSI
# cannot express. (A build without llvmpipe, as the phone's, gets the same library either way.)
# env.sh: MC_MESA, JOBS, LLVM_BIN (sp: llvm-config from there).
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
WHAT=${1:?usage: mk-mesa.sh rel|debug|sp|base REV}
B=$MC_MESA
mkdir -p "$B"
cd "$B"
PATCH_NAMES="tools/mesa/air-frontend.patch tools/mesa/metal/air-ir3.patch tools/mesa/ir3-round-default.patch
	tools/mesa/metal/ir3-shift-split.patch tools/mesa/metal/ir3-ssbo-subdword.patch
	tools/mesa/metal/ir3-cf-mixed-width.patch tools/mesa/metal/ir3-thread-grid-input.patch
	tools/mesa/metal/air-metal.patch tools/mesa/metal/fd6-compute-views.patch tools/mesa/metal/nir-phi-precision-8bit.patch
	tools/mesa/metal/fd6-write-before-isam.patch tools/mesa/metal/ir3-without-isam.patch
	tools/mesa/metal/ntt-array-writemask.patch"
TWEAK=swrast-1   # the version of this script's own change (below): a new one re-extracts the tree

if [ ! -f mesa-$MESA_VERSION.tar.xz ]; then
	curl -fsSL --retry 6 --retry-delay 15 --retry-all-errors -o mesa-$MESA_VERSION.tar.xz.part \
		https://archive.mesa3d.org/mesa-$MESA_VERSION.tar.xz
	mv mesa-$MESA_VERSION.tar.xz.part mesa-$MESA_VERSION.tar.xz
fi
echo "$MESA_SHA256  mesa-$MESA_VERSION.tar.xz" | sha256sum -c --quiet
python3 -c 'import mako, yaml, packaging' 2> /dev/null || {
	[ -x venv/bin/python3 ] || { python3 -m venv venv && venv/bin/pip -q install mako pyyaml packaging; }
	PATH=$B/venv/bin:$PATH
}

# tree SRC ROOT TWEAK PATCH...: Mesa extracted into SRC, the patches applied, src/compiler/air -> ROOT's front-end
tree() {
	local src=$1 root=$2 tweak=$3 sum
	shift 3
	sum=$( { cat "$@"; echo "$tweak"; } | sha256sum | cut -d' ' -f1)
	if [ ! -d "$src" ] || [ "$(cat "$src/.mc-patches" 2> /dev/null)" != "$sum" ]; then
		rm -rf "$src" "$src.part"
		mkdir "$src.part"
		tar xJf mesa-$MESA_VERSION.tar.xz -C "$src.part" --strip-components=1
		for p in "$@"; do
			patch -s --no-backup-if-mismatch -d "$src.part" -p1 < "$p"
		done
		# glibc 2.43+ <stdlib.h> declares call_once / once_flag, which Mesa 25.0's src/c11 defines too
		glibc=$(ldd --version | head -1 | grep -o '[0-9]*\.[0-9]*$')
		if [ "$(printf '%s\n' 2.43 "$glibc" | sort -V | head -1)" = 2.43 ]; then
			python3 -I - "$src.part" <<-'PY'
				import sys
				root = sys.argv[1]
				p = root + '/src/c11/threads.h'
				s = open(p).read()
				old = "typedef pthread_once_t  once_flag;\n#  define ONCE_FLAG_INIT PTHREAD_ONCE_INIT\n"
				new = ("#  if defined(__GLIBC__) && __GLIBC_USE(ISOC23) && !defined(__cplusplus)\n"
				       "#    define C11_LIBC_HAS_CALL_ONCE 1\n#  else\n" + old.replace("#  define", "#    define") +
				       "#  endif\n")
				if old in s:
				    open(p, 'w').write(s.replace(old, new))
				p = root + '/src/c11/impl/threads_posix.c'
				s = open(p).read()
				old = "call_once(once_flag *flag, void (*func)(void))\n{\n    pthread_once(flag, func);\n}\n"
				if old in s and 'C11_LIBC_HAS_CALL_ONCE' not in s:
				    i = s.index(old)
				    j = s.rfind('\n\n', 0, i)
				    s = s[:j] + "\n\n#ifndef C11_LIBC_HAS_CALL_ONCE" + s[j:i + len(old)] + "#endif\n" + s[i + len(old):]
				    open(p, 'w').write(s)
			PY
		fi
		if [ "$tweak" != - ]; then
			python3 -I - "$src.part/src/gallium/drivers/freedreno/meson.build" <<-'PY'
				import sys
				p = sys.argv[1]
				s = open(p).read()
				i = s.index('libhakios_air = shared_library(')
				j = s.index('\n)\n', i)
				block = s[i:j]
				assert 'driver_softpipe' in block, 'libhakios_air no longer names driver_softpipe'
				open(p, 'w').write(s[:i] + block.replace('driver_softpipe', 'driver_swrast') + s[j:])
			PY
		fi
		echo "$sum" > "$src.part/.mc-patches"
		mv "$src.part" "$src"
	fi
	[ -d "$root/tools/mesa/metal/air" ] || { echo "mk-mesa.sh: $root has no tools/mesa/metal/air"; exit 1; }
	rm -rf "$src/src/compiler/air"
	ln -sfn "$root/tools/mesa/metal/air" "$src/src/compiler/air"
}

COMMON=(-Dplatforms= -Dvulkan-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=true
	-Dshader-cache=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools=
	-Dgallium-vdpau=disabled -Dgallium-va=disabled -Dgallium-xa=disabled -Dlmsensors=disabled -Dzstd=disabled
	-Dxmlconfig=disabled -Dexpat=disabled)
setup() {   # BUILDDIR SRC ARGS...
	local bd=$1 src=$2
	shift 2
	[ -f "$bd/build.ninja" ] && return 0
	meson setup "$bd" "$src" "$@" "${COMMON[@]}" > "meson-$bd.log" 2>&1 || { tail -40 "meson-$bd.log"; exit 1; }
}
targets() {    # BUILDDIR TARGET...
	local bd=$1 t0
	shift
	t0=$(date +%s)
	ninja -j"$JOBS" -C "$bd" "$@" > "ninja-$bd.log" 2>&1 ||
		{ grep -E -B2 -A12 'FAILED|error:' "ninja-$bd.log" | head -80; exit 1; }
	echo "mk-mesa.sh: $bd: $* in $(( $(date +%s) - t0 )) s"
}

FD=src/gallium/drivers/freedreno
case "$WHAT" in
rel)
	tree src "$MC_ROOT" $TWEAK $(for p in $PATCH_NAMES; do echo "$MC_ROOT/$p"; done)
	setup build-rel src --buildtype=release -Dc_args=-g -Db_ndebug=true -Dgallium-drivers=softpipe -Dllvm=disabled
	targets build-rel src/compiler/air/air2nir
	;;
debug)
	tree src "$MC_ROOT" $TWEAK $(for p in $PATCH_NAMES; do echo "$MC_ROOT/$p"; done)
	setup build-debug src --buildtype=debug -Db_ndebug=false -Dgallium-drivers=softpipe,freedreno \
		-Dfreedreno-kmds=msm -Dllvm=disabled -Dgles2=enabled -Dbuild-tests=true
	targets build-debug $FD/ir3_compiler
	;;
sp)
	tree src "$MC_ROOT" $TWEAK $(for p in $PATCH_NAMES; do echo "$MC_ROOT/$p"; done)
	[ -n "$LLVM_BIN" ] && [ -x "$LLVM_BIN/llvm-config" ] || { echo "mk-mesa.sh: no llvm-config (LLVM_BIN=$LLVM_BIN)"; exit 1; }
	printf "[binaries]\nllvm-config = '%s'\n" "$LLVM_BIN/llvm-config" > llvm.ini
	setup build-sp src --native-file "$B/llvm.ini" --buildtype=debugoptimized -Db_ndebug=false \
		-Dgallium-drivers=softpipe,llvmpipe,freedreno -Dfreedreno-kmds=msm -Dllvm=enabled -Dgles2=enabled \
		-Dbuild-tests=true
	targets build-sp src/compiler/air/air2nir $FD/libhakios.air.so $FD/air_metal_test $FD/air_run
	;;
base)
	REV=${2:?usage: mk-mesa.sh base REV}
	sha=$(git -C "$MC_ROOT" rev-parse --verify "$REV^{commit}")
	if [ "$(cat base-root/.rev 2> /dev/null)" != "$sha" ]; then
		rm -rf base-root build-base
		mkdir -p base-root
		git -C "$MC_ROOT" archive "$sha" tools/mesa | tar -x -C base-root
		echo "$sha" > base-root/.rev
	fi
	tree src-base "$B/base-root" - "$B/base-root/tools/mesa/air-frontend.patch"
	setup build-base src-base --buildtype=release -Dc_args=-g -Db_ndebug=true -Dgallium-drivers=softpipe -Dllvm=disabled
	targets build-base src/compiler/air/air2nir
	echo "mk-mesa.sh: base = $(git -C "$MC_ROOT" log -1 --format='%h %s' "$sha" | cut -c1-100)"
	;;
*)
	echo "usage: mk-mesa.sh rel|debug|sp|base REV"; exit 2 ;;
esac
