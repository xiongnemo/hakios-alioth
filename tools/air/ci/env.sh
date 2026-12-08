# The Metal front-end's host check (tools/air/ci, .github/workflows/metal-check.yml): the one place its
# directories, its Mesa and its LLVM are named. Sourced by every script here; anything may be set beforehand.
#   MC_WORK    everything this check makes (default build/metal-check in the repository, which .gitignore leaves out)
#   MC_CORPUS  the metallibs (fetch-corpus.sh): Apple's, fetched for the run and never kept
#   MC_OUT     the text reports -- the only thing a run keeps
#   MC_MESA    the host Mesa trees and builds (mk-mesa.sh)
#   JOBS       processes at a time (default: every processor)
#   LLVM_BIN   the LLVM whose llvm-as / llvm-dis / llc the checks use (default: the newest /usr/lib/llvm-N)
MC_ROOT=$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")/../../.." && pwd)
: "${MC_WORK:=$MC_ROOT/build/metal-check}"
: "${MC_CORPUS:=$MC_WORK/corpus}"
: "${MC_OUT:=$MC_WORK/out}"
: "${MC_MESA:=$MC_WORK/mesa}"
: "${JOBS:=$(nproc)}"
if [ -z "${LLVM_BIN:-}" ]; then
	for v in 20 19 18; do
		[ -x "/usr/lib/llvm-$v/bin/llc" ] && [ -x "/usr/lib/llvm-$v/bin/llvm-as" ] && { LLVM_BIN=/usr/lib/llvm-$v/bin; break; }
	done
fi
LLVM_BIN=${LLVM_BIN:-}
[ -n "$LLVM_BIN" ] && PATH=$LLVM_BIN:$PATH
MESA_VERSION=25.0.7
MESA_SHA256=592272df3cf01e85e7db300c449df5061092574d099da275d19e97ef0510f8a6
# the builds (mk-mesa.sh): release air2nir of the tree and of the base revision, the debug ir3_compiler, and the
# softpipe + llvmpipe library the sweep and kernelref run on
AIR2NIR_REL=$MC_MESA/build-rel/src/compiler/air/air2nir
AIR2NIR_BASE=$MC_MESA/build-base/src/compiler/air/air2nir
IR3_DEBUG=$MC_MESA/build-debug/src/gallium/drivers/freedreno/ir3_compiler
SPBUILD=$MC_MESA/build-sp
AIR2NIR_SP=$SPBUILD/src/compiler/air/air2nir
# the software renderer of everything but subgroup code (sw_screen_create's own default would be llvmpipe once
# llvmpipe is linked in; see mk-mesa.sh): the sweep and kernelref name it, function by function
: "${GALLIUM_DRIVER:=softpipe}"
export MC_ROOT MC_WORK MC_CORPUS MC_OUT MC_MESA JOBS LLVM_BIN PATH SPBUILD GALLIUM_DRIVER
mkdir -p "$MC_WORK" "$MC_OUT"
ulimit -c 0 2> /dev/null || true   # (a dying shader process writes no core file)
