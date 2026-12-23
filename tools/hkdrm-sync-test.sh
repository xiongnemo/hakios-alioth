#!/bin/sh
# Turnip's DRM sync objects (tools/mesa/hakios-drm/hakios.drm.sync.c) on this machine: tools/hkdrm_sync_test.c built
# against them, with a kernel of its own, and run. Of Linux's drm.h (Mesa's include/drm-uapi) the file needs a few
# numbers: written into a drm-uapi/drm.h of its own. The warnings Mesa makes errors are errors here too.
set -e
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/drm-uapi"
cat > "$tmp/drm-uapi/drm.h" <<'EOF'
#define DRM_COMMAND_BASE 0x40
#define DRM_SYNCOBJ_CREATE_SIGNALED (1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL (1 << 0)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT (1 << 1)
#define DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE (1 << 2)
EOF
cc -std=gnu11 -O2 -Wall -Wextra -Werror=missing-prototypes -Werror=implicit-function-declaration \
	-Werror=incompatible-pointer-types -Werror=int-conversion -I"$tmp" -Itools/mesa/hakios-drm \
	tools/hkdrm_sync_test.c tools/mesa/hakios-drm/hakios.drm.sync.c -lpthread -o "$tmp/hkdrm_sync_test"
"$tmp/hkdrm_sync_test"
