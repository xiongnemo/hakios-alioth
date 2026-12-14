#!/bin/bash
# The compute DSP's side (W10 P6.2), with upstream LLVM alone -- no Hexagon SDK, no QAIC, nothing of Qualcomm's:
#   OUT/libhakios_hvx_skel.so   the skel (skel/hakios_hvx_skel.c + isp_hvx.c + isp2_hvx.c), checked by check-skel.sh
#   OUT/isp_hvx_test            the same kernels and the skel's entry as a static Hexagon Linux program (qemu-hexagon)
#   OUT/isp_ref[_arm64]         camera_isp.c on the computer (and on arm64, its NEON road), the byte reference; it
#                               also makes PREVIEW2's parameters (OUT/params.bin), which isp_hvx_test reads on stdin
# and, when qemu-hexagon is there, runs them and compares (test/compare.py).
# usage: bash build.sh [OUT]
#   CLANG, LLD, READELF       (clang-19, ld.lld-19, llvm-readelf-19)
#   QEMU_HEXAGON              qemu-hexagon to run the test with (found on PATH otherwise; none: build only)
#   HOST_CC                   the reference's compiler (cc); ARM64_CC + QEMU_AARCH64: the arm64 reference too
#   SHELL_SO                  the phone's fastrpc_shell_unsigned_3 (local only): check the skel's imports against it
#   ISP_TUNING                a real tuning (tools/alioth-camtuning.py's; local only): PREVIEW2's cases R-U with it
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
mkdir -p "$out"
CLANG=${CLANG:-clang-19}
LLD=${LLD:-ld.lld-19}
export READELF=${READELF:-llvm-readelf-19}
HOST_CC=${HOST_CC:-cc}
root=$(cd "$here/../../.." && pwd)
ispsrc="$root/devices/redmi-k40/overlays/userland/src"
camh="$root/userland/src"

# the kernel's copy of the method table (bsd/dev/hakios.cdsp.c includes sys/hakios.cdsp_abi.h) is this one, byte for byte
kabi="$root/devices/redmi-k40/overlays/xnu/files/bsd/sys/hakios.cdsp_abi.h"
cmp -s "$here/hkdsp_abi.h" "$kabi" || { echo "build.sh: $kabi differs from hkdsp_abi.h: copy it over" >&2; exit 1; }
# ... and so is the camera's userland's (camera_isp.c, camera_device.c: the CPU's side of PREVIEW2, P6.4)
uabi="$ispsrc/hkdsp_abi.h"
cmp -s "$here/hkdsp_abi.h" "$uabi" || { echo "build.sh: $uabi differs from hkdsp_abi.h: copy it over" >&2; exit 1; }
echo "== the kernel's hakios.cdsp_abi.h = the userland's hkdsp_abi.h = hkdsp_abi.h"

hex=(--target=hexagon -mcpu=hexagonv66 -mhvx -mhvx-length=128b -O2 -G0 -ffreestanding -fno-builtin
	-fno-stack-protector -nostdlib -fno-strict-aliasing -std=gnu11 -Wall -Wextra -Werror)

echo "== skel"
"$CLANG" "${hex[@]}" -fPIC -fvisibility=hidden -c "$here/skel/hakios_hvx_skel.c" -o "$out/skel.o"
"$CLANG" "${hex[@]}" -fPIC -fvisibility=hidden -c "$here/isp_hvx.c" -o "$out/isp_hvx.pic.o"
"$CLANG" "${hex[@]}" -fPIC -fvisibility=hidden -c "$here/isp2_hvx.c" -o "$out/isp2_hvx.pic.o"
# (the loader mprotect()s each segment: 4 KB pages, read+execute and read+write only, no RELRO; lightforge-hvx's)
"$LLD" -shared -soname libhakios_hvx_skel.so --hash-style=sysv -z max-page-size=4096 -z norelro --no-rosegment \
	-z separate-loadable-segments -o "$out/libhakios_hvx_skel.so" "$out/skel.o" "$out/isp_hvx.pic.o" "$out/isp2_hvx.pic.o"
bash "$here/check-skel.sh" "$out/libhakios_hvx_skel.so" ${SHELL_SO:-}
# (12-12) a test-only twin with 2 MB more .bss, libhakios_hvx_big_skel.so: its load makes the DSP's loader grow the
# process's heap through apps_mem (ADD_PAGES) under Android too, as the kernel's 4 MB process did -- opened by
# android/hkdsp_fastrpc_test.c with its own URI (file:///libhakios_hvx_big_skel.so?hakios_hvx_skel_handle_invoke&...)
printf 'char hkdsp_pad[2 << 20] __attribute__((visibility("hidden"), used));\n' > "$out/pad.c"
"$CLANG" "${hex[@]}" -fPIC -fvisibility=hidden -c "$out/pad.c" -o "$out/pad.o"
"$LLD" -shared -soname libhakios_hvx_big_skel.so --hash-style=sysv -z max-page-size=4096 -z norelro --no-rosegment \
	-z separate-loadable-segments -o "$out/libhakios_hvx_big_skel.so" "$out/skel.o" "$out/isp_hvx.pic.o" \
	"$out/isp2_hvx.pic.o" "$out/pad.o"
bash "$here/check-skel.sh" "$out/libhakios_hvx_big_skel.so" ${SHELL_SO:-}

echo "== qemu test"
rm -f "$out"/t-*.o
for f in test/isp_hvx_test.c test/qemu_crt.c skel/hakios_hvx_skel.c isp_hvx.c isp2_hvx.c; do
	"$CLANG" --target=hexagon-unknown-linux-musl "${hex[@]:1}" -DHKDSP_QEMU -c "$here/$f" -o "$out/t-$(basename "$f" .c).o"
done
"$LLD" -static -e _start -o "$out/isp_hvx_test" "$out"/t-*.o

echo "== references"
"$HOST_CC" -O2 -std=gnu11 -I"$here" -I"$ispsrc" -I"$camh" -I"$here/test" "$here/test/isp_ref.c" -lm -o "$out/isp_ref"
if [ -n "${ARM64_CC:-}" ]; then
	$ARM64_CC -O2 -std=gnu11 -static -I"$here" -I"$ispsrc" -I"$camh" -I"$here/test" "$here/test/isp_ref.c" -lm \
		-o "$out/isp_ref_arm64"
fi

qh=${QEMU_HEXAGON:-$(command -v qemu-hexagon || command -v qemu-hexagon-static || true)}
if [ -z "$qh" ]; then
	echo "no qemu-hexagon: built only"
	exit 0
fi
# (-cpu v66 where qemu has the model, 8.1 on; before, its one CPU is a v67, which runs v66 code. QEMU_HEXAGON_OPTS:
# e.g. "-B 0x100000000 -R 0x8000000" on WSL 1, whose mmap cannot give qemu the low guest addresses it asks for)
cpu=()
# (the list read whole: grep -q would close the pipe early, and pipefail took qemu's SIGPIPE for "no v66")
models=$("$qh" -cpu help 2>/dev/null || true)
grep -qw v66 <<<"$models" && cpu=(-cpu v66)
echo "== run ($("$qh" --version | head -1), ${cpu[*]:-default CPU})"
# (the references first: PREVIEW2's parameters are camera_isp.c's, made by isp_ref; ISP_TUNING, local only: a real
# tuning from tools/alioth-camtuning.py for the cases R-U -- never in CI)
"$out/isp_ref" "$out/params.bin" ${ISP_TUNING:-} > "$out/ref.bin"
refs=("$out/ref.bin")
if [ -x "$out/isp_ref_arm64" ] && [ -n "${QEMU_AARCH64:-}" ]; then
	"$QEMU_AARCH64" "$out/isp_ref_arm64" "$out/params_arm64.bin" ${ISP_TUNING:-} > "$out/ref_arm64.bin"
	refs+=("$out/ref_arm64.bin")
fi
# shellcheck disable=SC2086
"$qh" ${QEMU_HEXAGON_OPTS:-} "${cpu[@]}" "$out/isp_hvx_test" < "$out/params.bin" > "$out/dsp.bin"
echo "HVX instructions the kernels use (each run by the test above):"
"${READELF%readelf*}objdump${READELF##*readelf}" -d --mcpu=hexagonv66 --mattr=+hvxv66,+hvx-length128b \
	"$out/t-isp_hvx.o" "$out/t-isp2_hvx.o" |
	grep -oE '(v[0-9]+(:[0-9]+)?(\.[a-z]+)?|vtmp\.h|q[0-3]) *= *[a-z0-9_]+' | sed -E 's/.*= *//' | sort | uniq -c | sort -rn |
	awk '{printf "%s(%s) ", $2, $1} END {print ""}'
python3 -I "$here/test/compare.py" "$out/dsp.bin" "${refs[@]}" | tee "$out/compare.md"
exit "${PIPESTATUS[0]}"
