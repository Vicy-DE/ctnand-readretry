#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Apply P6, and P17 (the SPL part) if it is there, to a copy of
# u-boot-2023.01 (no fuzz) and build Cubietruck_defconfig with
# CONFIG_NAND_SUNXI=y, so that the options default to y, three times:
# options at their defaults, forced on, off. The release's
# Cubietruck_defconfig has no NAND: the driver and the chip's geometry are
# added to the configuration unless the tree's defconfig has them already.
# Fails on a compiler warning in a touched file and checks the symbols in
# u-boot and in the SPL.
#
# Usage: uboot/build-check.sh [UBOOT_TREE]
#   PATCH  patch to check (default: the one next to this script)
#   PATCH_SPL  P17, applied after PATCH if the file exists (default: next
#          to this script; a path that does not exist skips it)
#   WORK   scratch directory (default: under $TMPDIR)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
TREE=${1:-$(cd "$HERE/../../.." && pwd)/u-boot-2023.01}
WORK=${WORK:-${TMPDIR:-/tmp}/ctnand_rr-uboot-build}
PATCH=${PATCH:-$HERE/P6-hynix-h27ucg8t2atr-read-retry.patch}
PATCH_SPL=${PATCH_SPL:-$HERE/P17-spl-hynix-h27ucg8t2atr-read-retry.patch}
CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabihf-}
JOBS=${JOBS:-$(nproc)}
TOUCHED='hynix_rr|nand_hynix|nand_base|sunxi_nand|board/sunxi/board|nand\.h|rawnand\.h'

rm -rf "$WORK"
mkdir -p "$WORK"
echo "== copy $TREE"
cp -a "$TREE" "$WORK/src"
cd "$WORK/src"
echo "== apply $(basename "$PATCH") (fuzz 0)"
patch -p1 -F0 --no-backup-if-mismatch <"$PATCH"
if [ -f "$PATCH_SPL" ]; then
	echo "== apply $(basename "$PATCH_SPL") (fuzz 0)"
	patch -p1 -F0 --no-backup-if-mismatch <"$PATCH_SPL"
fi
make -s mrproper

# without pylibfdt on the host (swig), do not try to build it: only the
# final binman image needs it
PYLIBFDT=()
python3 -c 'import libfdt' 2>/dev/null || PYLIBFDT=(CONFIG_PYLIBFDT=)

rc=0
build() { # tag enable(y/n/-)
	local o=$WORK/out-$1 log=$WORK/build-$1.log
	make -s O="$o" Cubietruck_defconfig
	if ! grep -q '^CONFIG_NAND_SUNXI=y' "$o/.config"; then
		sed -i '/CONFIG_MTD\(_RAW_NAND\)\? is not set\|^CONFIG_MTD\(_RAW_NAND\)\?=/d' "$o/.config"
		cat >>"$o/.config" <<-'EOC'
			CONFIG_MTD=y
			CONFIG_MTD_RAW_NAND=y
			CONFIG_NAND_SUNXI=y
			CONFIG_CMD_NAND=y
			CONFIG_CMD_MTD=y
			CONFIG_SYS_NAND_BLOCK_SIZE=0x200000
			CONFIG_SYS_NAND_PAGE_SIZE=8192
			CONFIG_SYS_NAND_OOBSIZE=640
		EOC
	fi
	[ "$2" = - ] || sed -i '/CONFIG_\(SPL_\)\?NAND_HYNIX_H27UCG8T2ATR_READ_RETRY/d' "$o/.config"
	if [ "$2" = - ]; then
		:
	elif [ "$2" = y ]; then
		echo "CONFIG_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY=y" >>"$o/.config"
		echo "CONFIG_SPL_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY=y" >>"$o/.config"
	else
		echo "# CONFIG_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY is not set" >>"$o/.config"
		echo "# CONFIG_SPL_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY is not set" >>"$o/.config"
	fi
	make -s O="$o" olddefconfig
	grep -E '^CONFIG_(NAND_SUNXI|MTD_RAW_NAND|(SPL_)?NAND_HYNIX_H27UCG8T2ATR_READ_RETRY)=' "$o/.config" | sed 's/^/   /'
	echo "== build $1 (log $log)"
	set +e
	make O="$o" CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS" "${PYLIBFDT[@]}" >"$log" 2>&1
	local mrc=$?
	set -e
	echo "   make exit $mrc"
	local nwarn
	nwarn=$(grep -E 'warning:' "$log" | grep -cE "$TOUCHED" || true)
	echo "   warnings in touched files: $nwarn"
	[ "$nwarn" = 0 ] || rc=1
	grep -E 'warning:|error:' "$log" | grep -E "$TOUCHED" | sed 's/^/   /' || true
	echo "   warnings, whole build: $(grep -c 'warning:' "$log" || true)"
	if [ -f "$o/u-boot" ]; then
		ls -l "$o/u-boot.bin" "$o/spl/u-boot-spl.bin" 2>/dev/null | sed 's/^/   /'
		"${CROSS_COMPILE}nm" "$o/u-boot" | grep -E ' (nand_hynix_h27ucg8t2atr_rr_init|nand_hynix_rr_quiesce|board_quiesce_devices|hynix_rr_init_chip)$' | sed 's/^/   /' || true
		# the SPL part: the shared table check and the SPL's own code
		"${CROSS_COMPILE}nm" "$o/spl/u-boot-spl" 2>/dev/null | grep -E ' (hynix_rr_parse|hrr_spl_set_level|hrr_spl)$' | sed 's/^/   spl: /' || true
	else
		echo "   no u-boot ELF"; rc=1
	fi
	if [ $mrc != 0 ]; then
		echo "   last errors:"; grep -E 'error|Error|No module' "$log" | tail -8 | sed 's/^/   /'
		# binman needs pylibfdt (swig); everything before it must have built
		if [ -f "$o/u-boot.bin" ] && [ -f "$o/spl/u-boot-spl.bin" ] &&
		   grep -qE "No module named 'libfdt'|from 'libfdt'" "$log"; then
			echo "   NOTE: only the final binman image failed (no pylibfdt on this host)"
		else
			rc=1
		fi
	fi
}
build default -
build rr y
build norr n
echo "result: $([ $rc = 0 ] && echo PASS || echo FAIL)"
exit $rc
