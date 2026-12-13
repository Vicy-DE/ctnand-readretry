#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# /init of the ctnand_rr QEMU test (PID 1, busybox ash, Debian 6.12.121 armmp).
# TEST ONLY. Loads simsunxi (simulated sunxi NAND controller + Hynix bus model)
# and ctnand_rr in several configurations and checks the results through
# debugfs, sysfs and /dev/mtd2. Ends with a reboot to exercise the reboot
# notifier; the host runner checks the console log.
#
# With rrtest=<scenario> on the kernel command line it runs one restart or
# panic scenario of the emergency restore instead (SPEC 5.3), with the test
# build of ctnand_rr ($M/test/ctnand_rr.ko, which drives simsunxi's model of
# the controller registers), and ends in that restart or panic.
PATH=/bin:/sbin
export PATH
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs devtmpfs /dev
/bin/busybox --install -s /bin
mount -t debugfs debugfs /sys/kernel/debug
exec </dev/console >/dev/console 2>&1
echo 8 >/proc/sys/kernel/printk

RR=/sys/kernel/debug/ctnand_rr
SIM=/sys/kernel/debug/simsunxi
M=/lib/modules
CHECKS=0
FAILS=0

ok() { CHECKS=$((CHECKS + 1)); echo "RRTEST ok   $*"; }
bad() { CHECKS=$((CHECKS + 1)); FAILS=$((FAILS + 1)); echo "RRTEST FAIL $*"; }
eq() { if [ "$2" = "$3" ]; then ok "$1 ($2)"; else bad "$1: got '$2', want '$3'"; fi; }
has() { if echo "$2" | grep -q -- "$3"; then ok "$1"; else bad "$1: '$2' lacks '$3'"; fi; }
section() { echo; echo "RRTEST ==== $*"; }

mode() { awk '$1 == "mode" { print $2 }' $RR/state; }
stat() { awk -v k="$1" '$1 == k { print $2 }' $RR/stats; }
rec_at() { awk -v l="$1" '$1 == "recovered_at" { print $(l + 1) }' $RR/stats; }
sim() { cat $SIM/$1; }
# absolute page of the chip, read through /dev/mtd2 (rootfs starts at page 2048)
readpage() { dd if=/dev/mtd2 bs=8192 skip=$(($1 - 2048)) count=1 of=/dev/null 2>/dev/null; }
readsub() { dd if=/dev/mtd2 bs=1024 skip=$((($1 - 2048) * 8)) count=1 of=/dev/null 2>/dev/null; }
ecc_failures() { cat /sys/class/mtd/mtd2/ecc_failures; }

sim_load() { SIMARGS="${*:-defaults}"; insmod $M/simsunxi.ko "$@" || bad "insmod simsunxi $*"; }
# every bus cycle the simulated chip has seen since simsunxi was loaded; the
# host runner collects the RRTRACE lines and compares them with the golden file
TRACES=0
trace() {
	TRACES=$((TRACES + 1))
	echo "RRTRACE == simsunxi instance $TRACES: $SIMARGS"
	sed 's/^/RRTRACE /' $SIM/trace
}
sim_unload() { trace; rmmod simsunxi || bad "rmmod simsunxi"; }
rr_load() { insmod $M/ctnand_rr.ko "$@" || bad "insmod ctnand_rr $*"; }
rr_unload() { rmmod ctnand_rr || bad "rmmod ctnand_rr"; }
sim_clean() {
	eq "$1: no protocol violation" "$(sim violations)" 0
	[ "$(sim violations)" = 0 ] || echo "RRTEST      last violation: $(sim last_violation)"
	eq "$1: no program/erase opcode" "$(sim program_erase)" 0
	eq "$1: controller registers used correctly" "$(sim nfc_violations)" 0
	[ "$(sim nfc_violations)" = 0 ] || echo "RRTEST      last: $(sim nfc_last_violation)"
}
rrt_load() { insmod $M/test/ctnand_rr.ko "$@" || bad "insmod test/ctnand_rr $*"; }
last() { awk '$1 == "last" { sub(/^last +/, ""); print }' $RR/state; }

# --- one restart or panic scenario per boot (rrtest=...) --------------------
scenario() {
	section "boot rrtest=$1"
	sim_load
	rrt_load probe_only=1
	has "$1: emergency restore ready" "$(cat $RR/state)" "emergency   ready (NFC CTL 00000301, R/B 0)"
	case $1 in
	sysrq)	# sysrq-b at level 6, chip->lock held by another thread
		echo 6 >$RR/force_level
		echo 1 >$SIM/hold_chip_lock
		eq "$1: level 6" "$(sim level)" 6 ;;
	panic)	# oops -> panic (oops=panic panic=-1) at level 4, the controller
		# stuck in a DMA page operation of a stopped CPU
		echo 4 >$RR/force_level
		echo 1 >$SIM/nfc_mid_page
		echo 1 >$SIM/nfc_stuck
		eq "$1: level 4" "$(sim level)" 4 ;;
	panic0)	# the same with panic=0: panic() never restarts
		echo 4 >$RR/force_level
		echo 1 >$SIM/nfc_mid_page
		echo 1 >$SIM/nfc_stuck
		eq "$1: level 4" "$(sim level)" 4 ;;
	rbstuck) # sysrq-b at level 6 with R/B stuck low: give up in time
		echo 6 >$RR/force_level
		echo 1 >$SIM/nfc_rb_stuck
		eq "$1: level 6" "$(sim level)" 6 ;;
	reboot)	# reboot -f at level 6: the reboot notifier restores first
		echo 6 >$RR/force_level
		eq "$1: level 6" "$(sim level)" 6 ;;
	*)	bad "unknown scenario $1" ;;
	esac
	cat /sys/kernel/debug/simsunxi/trace >/dev/null	# mark: report what follows
	if [ "$FAILS" = 0 ]; then
		echo "RRTEST RESULT: PASS ($CHECKS checks before the $1)"
	else
		echo "RRTEST RESULT: FAIL ($FAILS of $CHECKS checks failed)"
	fi
	sync
	case $1 in
	sysrq | rbstuck) echo b >/proc/sysrq-trigger ;;
	panic | panic0) echo c >/proc/sysrq-trigger ;;
	reboot) reboot -f ;;
	esac
	sleep 10
	echo "RRTEST FAIL $1: still running"
	exec sleep 1000
}
SCEN=$(sed -n 's/.*rrtest=\([a-z0-9]*\).*/\1/p' /proc/cmdline)
[ -n "$SCEN" ] && scenario "$SCEN"

section "0. negative control: a command after address/data in one operation"
sim_load trapdemo=1
has "sunxi encoding sends the trailing 16h FIRST" "$(dmesg | grep 'trapdemo: first')" "first cycle is CMD 16h"
sim_unload

section "1. probe_only=1 readback=1"
sim_load
cat /proc/mtd
rr_load probe_only=1 readback=1
cat $RR/state
eq "mode" "$(mode)" probe_only
eq "chip at level 0" "$(sim level)" 0
eq "one OTP read" "$(sim otp_reads)" 1
eq "one OTP exit (FFh, 38h)" "$(sim otp_exits)" 1
sed -n 's/^level \([0-7]\)  */\1 /p' $RR/table >/tmp/t.rr
sed -n 's/^level \([0-7]\)  */\1 /p' $SIM/table >/tmp/t.sim
if cmp -s /tmp/t.rr /tmp/t.sim; then ok "table equals the chip's table"; else bad "table differs"; cat /tmp/t.rr /tmp/t.sim; fi
has "37h read-back is level 0" "$(cat $RR/regs)" "(level 0)"
has "state shows registers before/after" "$(cat $RR/state)" "regs        before"
f0=$(ecc_failures)
echo 5 >$RR/force_level
eq "force_level 5" "$(sim level)" 5
has "37h read-back is level 5" "$(cat $RR/regs)" "(level 5)"
readpage 4096
eq "page 4096 fails at level 5, no retry (not installed)" "$(($(ecc_failures) - f0))" 8
eq "still level 5 (nothing stepped)" "$(sim level)" 5
echo 3 >$RR/force_level
f0=$(ecc_failures)
readpage 4096
eq "page 4096 reads at level 3" "$(($(ecc_failures) - f0))" 0
echo 0 >$RR/force_level
eq "force_level 0" "$(sim level)" 0
echo 4 >$RR/force_level
rr_unload
eq "unload restored level 0" "$(sim level)" 0
sim_clean "probe_only"

section "2. enabled (auto), the core's retry loop"
rr_load
eq "mode" "$(mode)" enabled
f0=$(ecc_failures)
readpage 3000
eq "normal page: no sequence" "$(stat sequences)" 0
readpage 4096
eq "page 4096 recovered at level 3" "$(rec_at 3)" 1
eq "back at level 0" "$(sim level)" 0
readpage 4097
eq "page 4097 recovered at level 7" "$(rec_at 7)" 1
readpage 4098
eq "page 4098 exhausted" "$(stat exhausted)" 1
eq "exhausted page counted once by MTD" "$(($(ecc_failures) - f0))" 8
eq "back at level 0" "$(sim level)" 0
readpage 4100
eq "page 4100 recovered at level 1" "$(rec_at 1)" 1
readsub 4100
eq "subpage read of 4100 recovered at level 1" "$(rec_at 1)" 2
if readpage 4099; then bad "page 4099: read at level 1 should fail with EIO"; else ok "page 4099: EIO passed up"; fi
sleep 1
eq "io abort counted" "$(stat io_aborts)" 1
eq "stale level restored by the module" "$(stat stale_restores)" 1
eq "back at level 0 after the abort" "$(sim level)" 0
readpage 4099
eq "page 4099 now recovered at level 2" "$(rec_at 2)" 1
eq "sequences" "$(stat sequences)" 7
eq "recovered" "$(stat recovered)" 5
eq "attempts (3+7+7+1+1+1+2)" "$(stat attempts)" 22
eq "out_of_order" "$(stat out_of_order)" 0
cat $RR/stats
if rmmod simsunxi 2>/dev/null; then bad "simsunxi unloaded while ctnand_rr holds it"; sim_load; else ok "simsunxi pinned while bound"; fi
sim_clean "enabled"
rr_unload
eq "unload: level 0" "$(sim level)" 0
f0=$(ecc_failures)
readpage 4096
eq "after unload: no retry (hook removed)" "$(($(ecc_failures) - f0))" 8
sim_unload

section "3. selection and refusals"
for case in "allbad:refused:fewer than 2" "header:refused:header" "flat:refused:identical" \
	    "differ:refused:differ" "onebad:enabled:" "transient:enabled:"; do
	o=${case%%:*}; rest=${case#*:}; want=${rest%%:*}; why=${rest#*:}
	sim_load otp=$o
	rr_load mtd=rootfs
	eq "otp=$o: mode" "$(mode)" "$want"
	[ -n "$why" ] && has "otp=$o: reason" "$(cat $RR/state)" "$why"
	case $o in
	allbad|header|flat|differ)
		eq "otp=$o: 5 OTP reads, 5 exits" "$(sim otp_reads)/$(sim otp_exits)" 5/5
		eq "otp=$o: no level written (only the unlock frames)" "$(sim commits)" 5 ;;
	transient)
		has "otp=transient: third attempt" "$(cat $RR/state)" "attempts 3" ;;
	onebad)
		has "otp=onebad: copy 0 bad, copy 1 used" "$(cat $RR/state)" "intact fe (7), used 1" ;;
	esac
	sim_clean "otp=$o"
	rr_unload
	sim_unload
done

sim_load noscramble=1
c0=$(sim cycles)
rr_load
eq "no NAND_NEED_SCRAMBLING: refused" "$(mode)" refused
has "reason" "$(cat $RR/state)" "SCRAMBLING"
eq "nothing sent to the chip" "$(sim cycles)" "$c0"
rr_unload
sim_unload

sim_load wrongid=1
c0=$(sim cycles)
rr_load
eq "other chip, auto: not bound" "$(mode)" unbound
rr_unload
rr_load mtd=0
eq "other chip, mtd=0: refused" "$(mode)" refused
has "reason" "$(cat $RR/state)" "chip ID"
eq "nothing sent to the chip" "$(sim cycles)" "$c0"
rr_unload
sim_unload

section "4. load order: ctnand_rr first, chip appears later"
rr_load mtd=2
eq "before the chip: unbound" "$(mode)" unbound
sim_load
eq "bound when mtd2 appeared" "$(mode)" enabled
readpage 4096
eq "retry works" "$(rec_at 3)" 1
rr_unload
sim_unload

section "5. sunxi no-R/B parser (wait by status polling)"
sim_load norb=1
rr_load readback=1
eq "mode" "$(mode)" enabled
readpage 4097
eq "page 4097 recovered at level 7" "$(rec_at 7)" 1
has "read-back level 0" "$(cat $RR/regs)" "(level 0)"
sim_clean "norb"
rr_unload
sim_unload

section "6. boot0 area: no read-retry (SPEC 5.4)"
sim_load
rr_load
eq "mode" "$(mode)" enabled
has "state shows the boot area" "$(cat $RR/state)" "boot_area   4 blocks, 1024 pages not retried"
s0=$(stat sequences)
dd if=/dev/mtd0 bs=8192 skip=1023 count=1 of=/dev/null 2>/dev/null
eq "page 1023 (spl) fails at level 0: no sequence" "$(stat sequences)" "$s0"
eq "page 1023: counted as a boot area skip" "$(stat boot_area_skips)" 1
eq "page 1023: chip still at level 0" "$(sim level)" 0
has "page 1023: notice in the log" "$(dmesg | grep 'boot0 area')" "page 1023"
dd if=/dev/mtd0 bs=1024 skip=$((1023 * 8)) count=1 of=/dev/null 2>/dev/null
eq "subpage of 1023: no sequence" "$(stat sequences)" "$s0"
eq "subpage of 1023: second skip" "$(stat boot_area_skips)" 2
dd if=/dev/mtd1 bs=8192 skip=0 count=1 of=/dev/null 2>/dev/null
eq "page 1024 (uboot) recovered at level 3" "$(rec_at 3)" 1
eq "page 1024: one sequence" "$(stat sequences)" $((s0 + 1))
eq "page 1024: back at level 0" "$(sim level)" 0
rr_unload
rr_load boot_blocks=0
has "boot_blocks=0" "$(cat $RR/state)" "boot_area   0 blocks, 0 pages not retried"
dd if=/dev/mtd0 bs=8192 skip=1023 count=1 of=/dev/null 2>/dev/null
eq "boot_blocks=0: page 1023 recovered at level 3" "$(rec_at 3)" 1
eq "boot_blocks=0: no skip" "$(stat boot_area_skips)" 0
sim_clean "boot area"
rr_unload
sim_unload

section "7. emergency restore through the controller registers (test build, probe_only)"
sim_load
rrt_load probe_only=1
has "state: emergency ready" "$(cat $RR/state)" "emergency   ready (NFC CTL 00000301, R/B 0), tracked level 0"
echo 1 >$RR/emergency_restore
has "at level 0: nothing to restore" "$(dmesg | tail -n 2)" "debugfs: chip at level 0, nothing to restore"
eq "at level 0: no register touched" "$(sim nfc_cmds)" 0
echo 5 >$RR/force_level
has "tracked level 5" "$(cat $RR/state)" "tracked level 5"
echo 1 >$RR/emergency_restore
eq "level 5 -> 0" "$(sim level)" 0
has "last: from level 5, read back level 0" "$(last)" "debugfs: level 5, result 0,"
has "read-back" "$(last)" "(level 0)"
has "pr_emerg line" "$(dmesg | grep 'debugfs: chip was at level 5')" "level 0 written in"
eq "26 commands: FFh, 8 frames, a page read, 8 read-backs" "$(sim nfc_cmds)" 26
echo 6 >$RR/force_level
echo 1 >$SIM/nfc_mid_page
echo 1 >$SIM/nfc_stuck
echo 1 >$RR/emergency_restore
eq "stuck controller, DMA state left behind: level 0" "$(sim level)" 0
has "stuck controller: reset" "$(last)" "flags nfc-busy nfc-reset,"
eq "one controller reset" "$(sim nfc_resets)" 1
echo 3 >$RR/force_level
echo 300 >$SIM/nfc_rb_busy_polls
echo 1 >$RR/emergency_restore
eq "chip busy: level 0" "$(sim level)" 0
has "chip busy: waited" "$(last)" "flags chip-busy,"
echo 2 >$RR/force_level
echo 1 >$SIM/nfc_rb_stuck
if echo 1 2>/dev/null >$RR/emergency_restore; then bad "R/B stuck: restore should fail"; else ok "R/B stuck: restore fails"; fi
has "R/B stuck: failed step" "$(last)" "at wait for R/B"
eq "R/B stuck: chip still at level 2" "$(sim level)" 2
echo 0 >$SIM/nfc_rb_stuck
if echo 1 2>/dev/null >$RR/emergency_restore; then bad "failed attempt repeated"; else ok "a failed attempt is not repeated"; fi
eq "regs through the driver: level 2" "$(sim level)" 2
sim_clean "emergency (debugfs)"
rr_unload
eq "unload restores level 0 through the driver" "$(sim level)" 0
sim_unload

section "8. reboot notifier (probe_only, chip left at level 6)"
sim_load
rr_load probe_only=1
echo 6 >$RR/force_level
eq "level 6 before reboot" "$(sim level)" 6
trace	# what follows is printed by simsunxi's reboot notifier

echo
if [ "$FAILS" = 0 ]; then
	echo "RRTEST RESULT: PASS ($CHECKS checks)"
else
	echo "RRTEST RESULT: FAIL ($FAILS of $CHECKS checks failed)"
fi
sync
reboot -f
sleep 10
