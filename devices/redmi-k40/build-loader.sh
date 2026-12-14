#!/bin/bash
set -euo pipefail
DEVICE_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$DEVICE_DIR/../.." && pwd)
OUT="$ROOT/out/redmi-k40"
mkdir -p "$OUT"
if [ ! -f "$OUT/identity.h" ]; then
  [ -f "$ROOT/xnuloader/identity.h" ] || "$ROOT/xnuloader/mkidentity.sh"
  cp "$ROOT/xnuloader/identity.h" "$OUT/identity.h"
fi
if [ ! -f "$OUT/owner_key.h" ]; then
  printf '#define OWNER_KEY_PINNED 0\nstatic const uint8_t owner_key[32] = {0};\nstatic const char owner_key_fp[] = "";\n' > "$OUT/owner_key.h"
fi
[ -z "${OWNER_KEY_H:-}" ] || cp "$OWNER_KEY_H" "$OUT/owner_key.h"
if [ ! -f "$OUT/darwin_identity.h" ] || [ -n "${DARWIN_ID:-}" ]; then
  python3 "$DEVICE_DIR/tools/darwinid.py" header "${DARWIN_ID:-}" "$OUT/darwin_identity.h"
fi
# the USB serial the loader shows to fastboot: $LOADER_SERIAL, else the first line of fw-usb/serial (your phone's own
# serial, kept out of the repository like the rest of fw-*), else "xnuloader"
SERIAL=${LOADER_SERIAL:-}
[ -n "$SERIAL" ] || [ ! -f "$ROOT/fw-usb/serial" ] || SERIAL=$(head -1 "$ROOT/fw-usb/serial" | tr -d '\r\n ')
SERIAL=${SERIAL:-xnuloader}
python3 - "$SERIAL" > "$OUT/loader_serial.h" <<'EOF'
import sys
s = sys.argv[1]
d = [2 + 2 * len(s), 3] + [x for c in s for x in (ord(c), 0)]
print('static const uint8_t usb_str_serial[%d] = { %s };' % (len(d), ', '.join(map(str, d))))
EOF
# the kernel's DWC3 core (its fastboot mode) for the loader's own USB link ("oem usb-own")
DWC3_DIR="$DEVICE_DIR/overlays/xnu/files/bsd/dev"
CFLAGS=(--target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector -fshort-wchar
  -mgeneral-regs-only -O1 -Wall -Wextra -Wno-unused-parameter)
# (2026-12-14) LOADER_BOOTPART=1: the dual-boot loader (loader/bootpart.c: the iOS bundle from boot_a's free space,
# "oem handoff"), for tools/mkdualboot.py -- as out/redmi-k40/loader-bootpart.efi; loader.efi stays the default one
DEFS=(-DLOADER_UMI -DLOADER_ALIOTH)
NAME=loader
if [ "${LOADER_BOOTPART:-0}" = 1 ]; then
  DEFS+=(-DLOADER_BOOTPART)
  NAME=loader-bootpart
fi
clang "${CFLAGS[@]}" "${DEFS[@]}" \
  -I"$OUT" -I"$DEVICE_DIR/loader" -I"$DWC3_DIR" -c "$DEVICE_DIR/loader/loader.c" -o "$OUT/$NAME.obj"
clang "${CFLAGS[@]}" -I"$DWC3_DIR" -c "$DWC3_DIR/hakios.dwc3.c" -o "$OUT/dwc3.obj"
lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA1000000 \
  /out:"$OUT/$NAME.efi" "$OUT/$NAME.obj" "$OUT/dwc3.obj"
ls -l "$OUT/$NAME.efi"
