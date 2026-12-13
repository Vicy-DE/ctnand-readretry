#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Build ctnand_rr.ko against the Debian 6.12.121 armmp tree and the Armbian
# 6.18.38 headers, each in a fresh copy of the sources (nothing is written
# into this directory or into the kernel trees), once plain and once W=1.
# Fails on any compiler or modpost warning, then checks vermagic and every
# imported symbol CRC with the QEMU rig's modcheck.py.
#
# Usage: tools/build-kmod.sh
#   BUILD_ROOT  scratch directory (default: under $TMPDIR)
#   HANDOFF     directory holding the kernel trees below (default: two levels
#               up, the layout this project is developed in); K612, REF612,
#               K618 and REF618 can also be set one by one
set -euo pipefail

SRC=$(cd "$(dirname "$0")/.." && pwd)
HANDOFF=${HANDOFF:-$(cd "$SRC/../.." && pwd)}
BUILD_ROOT=${BUILD_ROOT:-${TMPDIR:-/tmp}/ctnand_rr-build}
CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabihf-}
MODCHECK=$HANDOFF/ctnand/test/qemu/tools/modcheck.py

K612=${K612:-$HANDOFF/ctnand/test/qemu/kdir/usr/src/linux-headers-6.12.121+deb13-armmp}
REF612=${REF612:-$HANDOFF/ctnand/test/qemu/dl/linux-image-armmp/x/usr/lib/modules/6.12.121+deb13-armmp/kernel/drivers/mtd/nand/raw/sunxi_nand.ko.xz}
K618=${K618:-$HANDOFF/armbian/x-268-headers/usr/src/linux-headers-6.18.38-current-sunxi}
REF618=${REF618:-$HANDOFF/armbian/x-268-image/lib/modules/6.18.38-current-sunxi/kernel/drivers/mtd/nand/raw/sunxi_nand.ko}

rc=0
build() { # tag kdir ref extra...
	local tag=$1 kdir=$2 ref=$3 dst log ko nwarn
	shift 3
	dst=$BUILD_ROOT/$tag
	log=$BUILD_ROOT/$tag.log
	rm -rf "$dst"
	mkdir -p "$dst"
	cp "$SRC"/{Kbuild,ctnand_rr_main.c,hynix_rr.c,hynix_rr.h,ctrr_pio.c,ctrr_pio.h} "$dst/"
	touch "$BUILD_ROOT/.stamp-$tag"
	echo "== $tag: $kdir $*"
	if ! make -C "$kdir" M="$dst" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
		"$@" modules >"$log" 2>&1; then
		echo "   BUILD FAILED (log $log)"; tail -30 "$log"; rc=1; return
	fi
	nwarn=$(grep -ciE 'warning:' "$log" || true)
	echo "   warnings: $nwarn (log $log)"
	grep -iE 'warning:|error:' "$log" || true
	[ "$nwarn" = 0 ] || rc=1
	# the kernel tree must be untouched
	if [ -n "$(find "$kdir" -newer "$BUILD_ROOT/.stamp-$tag" -print -quit)" ]; then
		echo "   ERROR: the build wrote into $kdir"; rc=1
	fi
	ko=$dst/ctnand_rr.ko
	[ -f "$ko" ] || { echo "   no module"; rc=1; return; }
	ls -l "$ko"
	# every import must be exported by the target kernel
	local sym missing=0
	for sym in $("${CROSS_COMPILE}nm" -u "$ko" | awk '{print $2}'); do
		if ! awk -v s="$sym" '$2 == s { f = 1 } END { exit !f }' "$kdir/Module.symvers"; then
			echo "   NOT EXPORTED: $sym"; missing=1
		fi
	done
	[ $missing = 0 ] && echo "   all $("${CROSS_COMPILE}nm" -u "$ko" | wc -l) imports are exported by the target kernel" || rc=1
	echo "   NAND/MTD imports: $("${CROSS_COMPILE}nm" -u "$ko" | awk '{print $2}' |
		grep -E 'nand|mtd' | tr '\n' ' ')"
	# vermagic and symbol CRCs (only meaningful with CONFIG_MODVERSIONS=y)
	if [ -f "$ref" ] && grep -q '^CONFIG_MODVERSIONS=y' "$kdir/.config"; then
		local refko=$BUILD_ROOT/$tag-ref.ko
		case $ref in *.xz) xz -dc "$ref" >"$refko" ;; *) cp "$ref" "$refko" ;; esac
		python3 -I "$MODCHECK" --symvers "$kdir/Module.symvers" --ref "$refko" "$ko" \
			>"$BUILD_ROOT/$tag.modcheck" 2>&1 || rc=1
		grep -E 'vermagic|__versions|RESULT' "$BUILD_ROOT/$tag.modcheck" | sed 's/^/   /'
	else
		echo "   vermagic: $("${CROSS_COMPILE}objcopy" -O binary --only-section=.modinfo "$ko" /dev/stdout |
			tr '\0' '\n' | sed -n 's/^vermagic=//p') (no MODVERSIONS in this kernel)"
	fi
}

mkdir -p "$BUILD_ROOT"
# Debian built 6.12 with gcc-14, this PC has gcc-15 for armhf (as in the rig)
build deb612 "$K612" "$REF612" CC="${CROSS_COMPILE}gcc"
build deb612-W1 "$K612" "$REF612" CC="${CROSS_COMPILE}gcc" W=1
build arm618 "$K618" "$REF618"
build arm618-W1 "$K618" "$REF618" W=1
echo "result: $([ $rc = 0 ] && echo PASS || echo FAIL)"
exit $rc
