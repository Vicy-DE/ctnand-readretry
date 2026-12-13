#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# TEST ONLY: run ctnand_rr in a QEMU guest with the stock Debian
# 6.12.121+deb13-armmp kernel, against simsunxi (simulated sunxi NAND
# controller + Hynix bus model). Modules are only ever loaded inside QEMU.
#
# Reuses, read-only, the downloads and Debian KDIR of the power-cut rig in
# ctnand/test/qemu (run its fetch-debs.sh / build-kdir.sh there first).
# Everything is built in $WORK (default $TMPDIR/ctnand_rr-qemu).
#
# Besides the guest's own checks, the wire trace (every bus cycle the
# simulated chip saw) must equal wire_trace.golden byte for byte.
#
# Usage: test/qemu/run-rr-test.sh      (or: make qemu-check)
#   RIG            directory with the Debian kernel files (default:
#                  ../../../test/qemu, i.e. ctnand/test/qemu)
#   WORK           scratch directory (default: under $TMPDIR)
#   UPDATE_GOLDEN  1 = rewrite wire_trace.golden (review the diff!)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
RRDIR=$(cd "$HERE/../.." && pwd)
HANDOFF=$(cd "$RRDIR/../.." && pwd)
RIG=${RIG:-$HANDOFF/ctnand/test/qemu}
WORK=${WORK:-${TMPDIR:-/tmp}/ctnand_rr-qemu}
KVER=6.12.121+deb13-armmp
KDIR=$RIG/kdir/usr/src/linux-headers-$KVER
VMLINUZ=$RIG/dl/linux-image-armmp/x/boot/vmlinuz-$KVER
BB=$RIG/dl/busybox-static-armhf/x/usr/bin/busybox
CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabihf-}
QEMU=${QEMU:-qemu-system-arm}
TMO=${TMO:-600}
GOLDEN=$HERE/wire_trace.golden

for f in "$KDIR/Makefile" "$VMLINUZ" "$BB"; do
	[ -e "$f" ] || { echo "missing $f (see $RIG/README.md)" >&2; exit 1; }
done
command -v "$QEMU" >/dev/null || { echo "$QEMU not found" >&2; exit 2; }

rm -rf "$WORK"
mkdir -p "$WORK"/{rr,sim,stage}

kbuild() { # dir
	make -C "$KDIR" M="$1" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
		CC="${CROSS_COMPILE}gcc" modules >"$1.log" 2>&1 ||
		{ tail -30 "$1.log"; exit 1; }
	if grep -qiE 'warning:' "$1.log"; then
		grep -iE 'warning:' "$1.log"; exit 1
	fi
}

cp "$RRDIR"/{Kbuild,ctnand_rr_main.c,hynix_rr.c,hynix_rr.h,ctrr_pio.c,ctrr_pio.h} "$WORK/rr/"
cp "$HERE"/simsunxi/{Kbuild,simsunxi_main.c} "$RRDIR"/test/hynix_model.[ch] "$RRDIR"/test/sunxi_nfc_model.[ch] \
	"$RRDIR"/hynix_rr.[ch] "$WORK/sim/"
kbuild "$WORK/rr"
kbuild "$WORK/sim"
echo "built: $(ls "$WORK"/rr/*.ko "$WORK"/sim/*.ko | tr '\n' ' ')"

S=$WORK/stage
mkdir -p "$S"/{bin,sbin,proc,sys,dev,tmp,lib/modules}
install -m 755 "$BB" "$S/bin/busybox"
ln -s busybox "$S/bin/sh"
install -m 755 "$HERE/init-rr.sh" "$S/init"
install -m 644 "$WORK/rr/ctnand_rr.ko" "$WORK/sim/simsunxi.ko" "$S/lib/modules/"
(
	cd "$S"
	fakeroot -- sh -c 'mknod -m 600 dev/console c 5 1 && mknod -m 666 dev/null c 1 3 &&
		find . -mindepth 1 | LC_ALL=C sort | cpio --quiet -o -H newc -R 0:0'
) | gzip -9n >"$WORK/initrd.img"

LOG=$WORK/console.log
echo "booting $VMLINUZ (log $LOG)"
set +e
timeout -k 5 "$TMO" "$QEMU" -M virt -cpu cortex-a15 -m 256 -nographic -no-reboot \
	-kernel "$VMLINUZ" -initrd "$WORK/initrd.img" \
	-append "console=ttyAMA0 panic=-1 oops=panic" </dev/null >"$LOG" 2>&1
qrc=$?
set -e

grep -E 'RRTEST (FAIL|====|RESULT)|ctnand_rr:|simsunxi: at reboot: level' "$LOG" || true
rc=0
grep -q 'RRTEST RESULT: PASS' "$LOG" || { echo "FAIL: guest checks"; rc=1; }
grep -q 'simsunxi: at reboot: level 0, violations 0, program/erase 0' "$LOG" ||
	{ echo "FAIL: reboot notifier did not restore level 0"; rc=1; }
if grep -nE 'BUG:|WARNING:|Oops|Unable to handle|INFO: task|Kernel panic|refcount_t' "$LOG"; then
	echo "FAIL: kernel warnings in the log"; rc=1
fi
# The wire trace: every bus cycle the simulated chip saw, per simsunxi
# instance, plus what the reboot notifier sent.
TRACE=$WORK/wire_trace.txt
{
	tr -d '\r' <"$LOG" | sed -n 's/^RRTRACE //p'
	echo "== at reboot"
	tr -d '\r' <"$LOG" | sed -n 's/^.*simsunxi: at reboot: cycle //p'
} >"$TRACE"
if grep -q TRUNCATED "$TRACE"; then
	echo "FAIL: wire trace truncated (raise HM_LOG_MAX)"; rc=1
fi
if [ "${UPDATE_GOLDEN:-0}" = 1 ]; then
	cp "$TRACE" "$GOLDEN"; echo "golden wire trace updated: $GOLDEN"
elif cmp -s "$TRACE" "$GOLDEN"; then
	echo "wire trace: $(grep -cv '^==' "$TRACE") bus cycles, identical to $(basename "$GOLDEN")"
else
	echo "FAIL: wire trace differs from $GOLDEN:"
	diff -u "$GOLDEN" "$TRACE" | head -40 || true
	rc=1
fi
echo "qemu exit $qrc; $(grep -c 'RRTEST ok' "$LOG") checks ok, $(grep -c 'RRTEST FAIL' "$LOG") failed"
echo "result: $([ $rc = 0 ] && echo PASS || echo FAIL)"
exit $rc
