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
# After the main boot, one boot per restart/panic scenario of the emergency
# restore (SPEC 5.3), with the test build of ctnand_rr (CTRR_TEST_NFC_EMU:
# register access through simsunxi's controller model instead of a mapping
# of the real controller) and two CPUs: sysrq-b with chip->lock held, panic
# with a stuck controller (panic=-1 and panic=0), sysrq-b with R/B stuck,
# reboot -f. The cycles each one sends are appended to the wire trace.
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
mkdir -p "$WORK"/{rr,rrt,sim,stage}

kbuild() { # dir
	make -C "$KDIR" M="$1" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" \
		CC="${CROSS_COMPILE}gcc" modules >"$1.log" 2>&1 ||
		{ tail -30 "$1.log"; exit 1; }
	if grep -qiE 'warning:' "$1.log"; then
		grep -iE 'warning:' "$1.log"; exit 1
	fi
}

cp "$RRDIR"/{Kbuild,ctnand_rr_main.c,hynix_rr.c,hynix_rr.h,ctrr_pio.c,ctrr_pio.h} "$WORK/rr/"
# the test build: the same sources, register access through simsunxi's model
cp "$WORK"/rr/* "$HERE"/simsunxi/simsunxi_nfc.h "$WORK/rrt/"
echo 'ccflags-y += -DCTRR_TEST_NFC_EMU' >>"$WORK/rrt/Kbuild"
cp "$HERE"/simsunxi/{Kbuild,simsunxi_main.c,simsunxi_nfc.h} "$RRDIR"/test/hynix_model.[ch] \
	"$RRDIR"/test/sunxi_nfc_model.[ch] "$RRDIR"/hynix_rr.[ch] "$RRDIR"/ctrr_pio.h "$WORK/sim/"
kbuild "$WORK/rr"
kbuild "$WORK/rrt"
kbuild "$WORK/sim"
echo "built: $(ls "$WORK"/rr/*.ko "$WORK"/rrt/*.ko "$WORK"/sim/*.ko | tr '\n' ' ')"

S=$WORK/stage
mkdir -p "$S"/{bin,sbin,proc,sys,dev,tmp,lib/modules}
install -m 755 "$BB" "$S/bin/busybox"
ln -s busybox "$S/bin/sh"
install -m 755 "$HERE/init-rr.sh" "$S/init"
install -m 644 "$WORK/rr/ctnand_rr.ko" "$WORK/sim/simsunxi.ko" "$S/lib/modules/"
install -D -m 644 "$WORK/rrt/ctnand_rr.ko" "$S/lib/modules/test/ctnand_rr.ko"
(
	cd "$S"
	fakeroot -- sh -c 'mknod -m 600 dev/console c 5 1 && mknod -m 666 dev/null c 1 3 &&
		find . -mindepth 1 | LC_ALL=C sort | cpio --quiet -o -H newc -R 0:0'
) | gzip -9n >"$WORK/initrd.img"

# boot LOG APPEND SMP [STOP]: run the guest; with STOP, end it once that
# line is in the log (a guest that halts instead of restarting)
boot() {
	local log=$1 append=$2 smp=$3 stop=${4:-} pid n=0
	set +e
	timeout -k 5 "$TMO" "$QEMU" -M virt -cpu cortex-a15 -smp "$smp" -m 256 \
		-nographic -no-reboot -kernel "$VMLINUZ" -initrd "$WORK/initrd.img" \
		-append "$append" </dev/null >"$log" 2>&1 &
	pid=$!
	if [ -n "$stop" ]; then
		while kill -0 "$pid" 2>/dev/null; do
			if grep -q -- "$stop" "$log"; then
				sleep 2
				kill "$pid"
				break
			fi
			n=$((n + 1))
			[ "$n" -lt "$TMO" ] || break
			sleep 1
		done
	fi
	wait "$pid"
	qrc=$?
	set -e
}

LOG=$WORK/console.log
echo "booting $VMLINUZ (log $LOG)"
boot "$LOG" "console=ttyAMA0 panic=-1 oops=panic" 1

grep -E 'RRTEST (FAIL|====|RESULT)|ctnand_rr:|simsunxi: at reboot: level' "$LOG" || true
rc=0
grep -q 'RRTEST RESULT: PASS' "$LOG" || { echo "FAIL: guest checks"; rc=1; }
grep -q 'simsunxi: at reboot: level 0, violations 0, program/erase 0' "$LOG" ||
	{ echo "FAIL: reboot notifier did not restore level 0"; rc=1; }
if grep -nE 'BUG:|WARNING:|Oops|Unable to handle|INFO: task|Kernel panic|refcount_t' "$LOG"; then
	echo "FAIL: kernel warnings in the log"; rc=1
fi
main_qrc=$qrc

# --- the restart and panic scenarios (SPEC 5.3) ------------------------------
# need LOG PATTERN WHAT: an extended regular expression that must match
HOK=0
HFAIL=0
hok() { echo "ok   $1"; HOK=$((HOK + 1)); }
hfail() { echo "FAIL $1"; HFAIL=$((HFAIL + 1)); rc=1; }
need() { if grep -qE -- "$2" "$1"; then hok "$3"; else hfail "$3"; fi; }
never() { if grep -qE -- "$2" "$1"; then hfail "$3"; grep -E -- "$2" "$1" | head -3; else hok "$3"; fi; }
restarted() { if [ "$qrc" = 0 ]; then hok "$1: the board restarted"; else hfail "$1: qemu exit $qrc"; fi; }
SCENARIOS="sysrq panic panic0 rbstuck reboot"
for sc in $SCENARIOS; do
	slog=$WORK/console-$sc.log
	panic=-1
	stop=
	if [ "$sc" = panic0 ]; then
		panic=0
		stop="end Kernel panic"
	fi
	echo "== scenario $sc (log $slog)"
	boot "$slog" "console=ttyAMA0 panic=$panic oops=panic rrtest=$sc" 2 "$stop"
	tr -d '\r' <"$slog" >"$slog.txt"
	l=$slog.txt
	need "$l" 'RRTEST RESULT: PASS' "$sc: guest checks before the event"
	never "$l" 'RRTEST FAIL' "$sc: no failed guest check"
	never "$l" 'BUG:|WARNING:|sleeping function called|scheduling while atomic|refcount_t|INFO: task|lock held when returning' \
		"$sc: no kernel warning (nothing slept, no lock taken)"
	need "$l" 'emergency restore ready: NFC CTL 00000301, CE0, R/B 0' "$sc: polled path ready"
	ok0='read back ([0-9a-f]{2} ){7}[0-9a-f]{2} \(level 0\)'
	case $sc in
	sysrq)
		need "$l" 'simsunxi: holding chip->lock' "$sc: chip->lock held by another thread"
		need "$l" "ctnand_rr: restart: chip was at level 6; level 0 written in [0-9]+ us; $ok0" \
			"$sc: restart handler wrote level 0, read back level 0"
		need "$l" 'simsunxi: at restart: level 0, violations 0, program/erase 0' "$sc: chip at level 0 at the reset"
		need "$l" 'simsunxi: at restart: controller commands 25, resets 0, violations 0' "$sc: 25 commands, registers used correctly"
		never "$l" 'simsunxi: at reboot' "$sc: reboot notifiers bypassed (emergency_restart)"
		restarted "$sc" ;;
	panic | panic0)
		need "$l" "ctnand_rr: panic: chip was at level 4; level 0 written in [0-9]+ us, controller was busy, controller reset; $ok0" \
			"$sc: panic notifier reset the stuck controller and wrote level 0"
		need "$l" 'simsunxi: at panic: level 0, violations 0, program/erase 0' "$sc: chip at level 0 after the notifier"
		need "$l" 'simsunxi: at panic: controller commands 25, resets 1, violations 0' "$sc: one controller reset, registers used correctly"
		if [ "$sc" = panic ]; then
			need "$l" 'ctnand_rr: restart: chip at level 0, nothing to restore' "$sc: restart handler: nothing left to do"
			need "$l" 'simsunxi: at restart: level 0, violations 0, program/erase 0' "$sc: chip at level 0 at the reset"
			restarted "$sc"
		else
			need "$l" 'end Kernel panic' "$sc: halted (panic=0)"
			never "$l" 'ctnand_rr: restart:' "$sc: no restart handler ran"
		fi ;;
	rbstuck)
		need "$l" 'ctnand_rr: restart: chip at level 6; writing level 0 FAILED at "wait for R/B" \(-110\) after [0-9]+ us, chip was busy, chip stayed busy' \
			"$sc: gave up at the R/B wait"
		us=$(sed -n 's/.*FAILED at "wait for R\/B" (-110) after \([0-9]*\) us.*/\1/p' "$l")
		if [ -n "$us" ] && [ "$us" -le 50000 ]; then hok "$sc: within the budget ($us us)"; else hfail "$sc: time '$us'"; fi
		need "$l" 'simsunxi: at restart: level 6, violations 0, program/erase 0' "$sc: chip left at level 6 (expected)"
		restarted "$sc" ;;
	reboot)
		need "$l" 'ctnand_rr: level 0 restored, read-retry removed' "$sc: reboot notifier restored level 0"
		need "$l" 'simsunxi: at reboot: level 0, violations 0, program/erase 0' "$sc: level 0 after the notifiers"
		need "$l" 'ctnand_rr: restart: chip at level 0, nothing to restore' "$sc: restart handler: nothing left to do"
		need "$l" 'simsunxi: at restart: level 0, violations 0, program/erase 0' "$sc: chip at level 0 at the reset"
		restarted "$sc" ;;
	esac
done

# The wire trace: every bus cycle the simulated chip saw, per simsunxi
# instance, plus what the reboot notifier sent, plus per scenario what was
# sent at the panic and at the restart.
TRACE=$WORK/wire_trace.txt
{
	tr -d '\r' <"$LOG" | sed -n 's/^RRTRACE //p'
	echo "== at reboot"
	tr -d '\r' <"$LOG" | sed -n 's/^.*simsunxi: at reboot: cycle //p'
	for sc in $SCENARIOS; do
		echo "== scenario $sc"
		sed -n 's/^.*simsunxi: at \(panic\|restart\|reboot\): cycle /\1 /p' "$WORK/console-$sc.log.txt"
	done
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
echo "main boot: qemu exit $main_qrc; $(grep -c 'RRTEST ok' "$LOG") checks ok, $(grep -c 'RRTEST FAIL' "$LOG") failed"
echo "scenarios: $(cat "$WORK"/console-*.log.txt | grep -c 'RRTEST ok') guest checks ok, $(cat "$WORK"/console-*.log.txt | grep -c 'RRTEST FAIL') failed; host checks $HOK ok, $HFAIL failed"
echo "result: $([ $rc = 0 ] && echo PASS || echo FAIL)"
exit $rc
