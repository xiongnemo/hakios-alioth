#!/bin/bash
# The corpus of the Metal front-end's host check, fetched for one run and never kept (nothing of it is uploaded or
# cached: the reports that come out of it are text):
#   rootfs/   every .metallib of the iOS 16.5 (20F66, iPhone X) root filesystem image, and QuartzCore's
#             default.pipelinelib (CoreAnimation's 451 specialised modules, ca.py) -- the root filesystem image is
#             read out of the IPSW on Apple's CDN with HTTP ranges (sysimage/fetch-from-ipsw.py), only these files
#             are unpacked from it (7-Zip 23 or newer reads APFS), and the image is deleted at once
#   flutter/  the three metallibs Impeller (Flutter's renderer) embeds in Flutter.framework, carved out of Flutter
#             Check (github.com/xiongnemo/ios-alioth-devtools, release v4: built from source there)
#   public/   alioth-tests.metallib, the System Check app's Metal test shaders (the same release)
# and the lists the other scripts read:
#   libs.txt         the corpus: every library above over 1 KB (the corpus report, the NIR diff, the sweep)
#   libs-phone.txt   the part of it the K40's system image carries (sysimage/select-system.py) + Flutter's, as keys
#                    (the path below MC_CORPUS, as the reports name a library):
#                    the 117 libraries the PC's check ran on until 12-09 (3628 functions translated then)
# usage: fetch-corpus.sh          (env.sh: MC_CORPUS; needs python3, curl, cc, 7zz or 7z)
set -euo pipefail
. "$(dirname "$(readlink -f "$0")")/env.sh"
HERE=$MC_ROOT/tools/air/ci
C=$MC_CORPUS
mkdir -p "$C"
SZ=$(command -v 7zz || command -v 7z) || { echo "fetch-corpus.sh: no 7zz / 7z"; exit 1; }
ROOTFS_DMG=096-04088-077.dmg
DEVTOOLS=https://github.com/xiongnemo/ios-alioth-devtools/releases/download/v4
AT_SHA256=d00d6e690a228f18be070001e2adfcf2bc2cba4fadda2f54e5da17ed9eb4aa35
FC_SHA256=a3c95da041452e28b76b78c3004eeb7e334e5ac30638c3cdd37511935b9a9275

if [ ! -f "$C/.done-rootfs" ]; then
	t0=$(date +%s)
	python3 "$MC_ROOT/sysimage/fetch-from-ipsw.py" $ROOTFS_DMG "$C/rootfs.dmg"
	t1=$(date +%s)
	"$SZ" l -slt "$C/rootfs.dmg" > "$C/rootfs.slt"
	# what to unpack: every regular *.metallib over 1 KB, and the two files of QuartzCore's pipeline library ca.py reads
	python3 -I - "$C/rootfs.slt" > "$C/want.txt" <<-'PY'
		import sys
		PL = 'System/Library/Frameworks/QuartzCore.framework/default.pipelinelib/'
		def entries(path):
		    e, started = {}, False
		    for line in open(path, errors='replace'):
		        line = line.rstrip('\n')
		        if line.startswith('----------'):
		            started = True
		            continue
		        if not started:
		            continue
		        if not line:
		            if e:
		                yield e
		            e = {}
		            continue
		        k, _, v = line.partition(' = ')
		        e[k] = v
		    if e:
		        yield e
		for e in entries(sys.argv[1]):
		    p = e.get('Path', '')
		    if e.get('Folder') == '+' or e.get('Symbolic Link'):
		        continue
		    if (p.endswith('.metallib') and int(e.get('Size') or 0) > 1024) or p in (PL + 'functions', PL + 'pipelines.desc'):
		        print(p)
	PY
	rm -rf "$C/rootfs"
	"$SZ" x -y -o"$C/rootfs" "$C/rootfs.dmg" @"$C/want.txt" > "$C/extract.log" 2>&1 || true
	# 7-Zip leaves a file compressed with LZBITMAP as an empty file and two attribute files: unzbm finishes them
	# (sysimage/fetch.sh does the same for the system image)
	cc -O2 -w -o "$MC_WORK/unzbm" "$MC_ROOT/xnu-deps/build/lzbitmap/unzbm.c" "$MC_ROOT/xnu-deps/build/lzbitmap/libzbitmap.c"
	find "$C/rootfs" -type f -name '*:com.apple.decmpfs' | sed 's/:com\.apple\.decmpfs$//' | tr '\n' '\0' |
		xargs -0 -r -n 200 "$MC_WORK/unzbm"
	left=$(find "$C/rootfs" -name '*:com.apple.*' | wc -l)
	[ "$left" -eq 0 ] || { echo "fetch-corpus.sh: $left files are still compressed"; exit 1; }
	got=$(find "$C/rootfs" -type f | wc -l)
	[ "$got" -eq "$(wc -l < "$C/want.txt")" ] || { echo "fetch-corpus.sh: $got files of $(wc -l < "$C/want.txt") unpacked"; tail -20 "$C/extract.log"; exit 1; }
	# which of them the phone's system image carries
	python3 "$MC_ROOT/sysimage/select-system.py" "$C/rootfs.slt" "$C/system.files" "$C/system.manifest" > /dev/null
	rm -f "$C/rootfs.dmg" "$C/rootfs.slt" "$C/system.manifest"
	echo "fetch-corpus.sh: root filesystem image: $((t1 - t0)) s to fetch, $(( $(date +%s) - t1 )) s to list and unpack" \
	     "$got files; the image deleted"
	touch "$C/.done-rootfs"
fi

get() {   # URL SHA256 FILE
	curl -fsSL --retry 6 --retry-delay 15 --retry-all-errors -o "$3" "$1"
	echo "$2  $3" | sha256sum -c --quiet || { echo "fetch-corpus.sh: $1 is not the file this check was written for"; exit 1; }
}
if [ ! -f "$C/.done-public" ]; then
	mkdir -p "$C/public" "$C/flutter"
	get "$DEVTOOLS/alioth-tests.metallib" $AT_SHA256 "$C/public/alioth-tests.metallib"
	get "$DEVTOOLS/FlutterCheck.ipa" $FC_SHA256 "$C/FlutterCheck.ipa"
	python3 -I "$HERE/flutter-metallibs.py" "$C/FlutterCheck.ipa" "$C/flutter"
	rm -f "$C/FlutterCheck.ipa"
	touch "$C/.done-public"
fi

find "$C/rootfs" -type f -name '*.metallib' -size +1k | LC_ALL=C sort > "$C/libs-rootfs.txt"
ls "$C"/flutter/*.metallib > "$C/libs-flutter.txt"
{ cat "$C/libs-rootfs.txt" "$C/libs-flutter.txt"; echo "$C/public/alioth-tests.metallib"; } > "$C/libs.txt"
# (as the other lists' keys: the path below MC_CORPUS)
sed 's#^#'"$C"'/rootfs/#' "$C/system.files" | LC_ALL=C sort | LC_ALL=C comm -12 - "$C/libs-rootfs.txt" |
	cat - "$C/libs-flutter.txt" | sed 's#^'"$C"'/##' > "$C/libs-phone.txt"
echo "fetch-corpus.sh: $(wc -l < "$C/libs.txt") libraries ($(wc -l < "$C/libs-rootfs.txt") of the root filesystem," \
     "$(wc -l < "$C/libs-flutter.txt") of Flutter, alioth-tests); $(wc -l < "$C/libs-phone.txt") of them in the phone's" \
     "image or Flutter's; $(du -sh "$C" | cut -f1) on the disk"
