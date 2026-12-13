# BENCH-TEST — ctnand_rr on a Cubietruck

**Run on one board on 2026-12-12: steps 1, 2, 3 and 5** (results in
section 7). Steps 1b, 4, 6 and 8 have not been run; step 8 needs
ctnand_rr 0.2. On any further board, start at step 1 again.

Short, safe order: read the table (`probe_only=1`, nothing installed), read
known-good pages at each level, and only then enable. Stop at the first
unexpected result, save the evidence, power-cycle. Do not skip step 1.

Safety facts (SPEC §2, §8): the module never sends a program or erase command.
It writes volatile chip registers only; a power cycle restores their power-on
values. Nothing is sent before every identity check has passed.

## 0. Preconditions

- Board boots from SD, USB or FEL, **not** from this NAND; serial console
  attached; power can be cut (ESP32 rig).
- Kernel with mainline `sunxi_nand` bound to the chip: `dmesg | grep -i nand`
  shows `Hynix H27UCG8T2ATR-BC 64G 3.3V 8-bit`. DT: `allwinner,rb = <0>`,
  `nand-ecc-strength = <40>`, `nand-ecc-step-size = <1024>`.
- No UBI attached and nothing mounted from the NAND (`cat /proc/mtd`,
  `ls /sys/class/ubi`).
- `ctnand_rr.ko` for the running kernel (`modinfo` vermagic matches
  `uname -r`), `mtd-utils` (`nanddump`), debugfs mounted at
  `/sys/kernel/debug`.
- Review what will be sent: `make sequences` (on the build PC).
- Known-good pages: a region **written with the mainline driver** (for example
  a U-Boot copy written with mainline ECC). Pages written by the BSP driver do
  not decode with mainline ECC and are useless here. If there is none, writing
  a test pattern to one spare block with `nandwrite` is a separate decision,
  outside this module.

Below: `D=/sys/kernel/debug/ctnand_rr`, `M=/dev/mtdN` = partition with the
known-good region, `OFF`/`LEN` = that region (page aligned, e.g. 1 MiB).

## 1. probe_only: read and validate the table

```sh
insmod ctnand_rr.ko probe_only=1 readback=1 mtd=N
dmesg | grep ctnand_rr
cat $D/state $D/table
cp $D/otp_raw /root/otp_raw.bin
```

Copy `otp_raw.bin` to the build PC and run
`build-user/print_sequences otp_raw.bin`: it validates the blob with the
module's parser and prints the level writes with the real values.

Expected: `OTP table valid (attempt 1, intact copies ff, using copy 0)`, eight
table rows, `registers before … after …`, `probe_only: level 0 written`;
`state` shows `mode probe_only`.

STOP if: `REFUSED` (keep `dmesg`, `state`, `otp_raw.bin`; power-cycle);
attempts > 1 or intact copies ≠ `ff` (note it; continue only with ≥ 6 intact
copies); `regs before` differs from level 0 of the table (the chip's power-on
thresholds are not row 0: stop and think before going on). If the module
refuses with `read-back after writing level 0 is …`, 37h may be unsupported
on this chip, or the writes had no effect: power-cycle, reload without
`readback=1`, and let step 3 decide which of the two it is.

A bus error in an OTP read is retried within the five attempts (SPEC §3.3);
`dmesg` then shows `earlier OTP read attempt(s) ended with a bus error` and
`state` shows `bus errors N`. Treat that like attempts > 1: note it, and find
the cause (timings, R/B# line) before enabling in step 5.

## 1b. Vendor's saved table in blocks 8-11 (only where it survives)

Allwinner's boot0 keeps a copy of the table in page 0 of blocks 8, 9, 10 or
11 and, when it finds one, uses it instead of reading the OTP page (SPEC §3.3
deviation 1). Where such a copy still exists it is an independent second
source for the table of step 1.

- **Applies only** to a board whose blocks 8-11 still hold the vendor's
  content (factory Android/Lubuntu NAND image, never repartitioned). Boards
  that ran the earlier ct4 chain had blocks 6-11 overwritten by the kernel:
  no saved table survives there, skip this step.
- **Read-only.** Nothing is written or erased; do not "repair" anything here.

```sh
# block n starts at n * 2 MiB; M0 = the mtd device that starts at offset 0
# (mtd-utils 2.x option names)
for n in 8 9 10 11; do
	nanddump --noecc --oob -s $((n * 0x200000)) -l 8192 -f /root/blk$n-raw.bin $M0
done
```

These are raw dumps (no ECC, with OOB), kept as evidence. The page is stored
in boot0's 1 KiB format (`PHY_SimpleRead_1K()`, VS:335), which mainline's
data-area ECC does not decode; to compare contents, decode it with a reader
for boot0-format pages (the vendor kernel or its tools). A valid saved copy
has spare bytes `00 4F 4F 42`, 64 value bytes and then their 64 inverses
(VS:337-349).

Expected: the 64 value bytes equal bytes 2..65 of `otp_raw.bin` (copy 0 of
the OTP table, the rows of `$D/table`).

STOP if a decoded saved copy differs from the OTP table: the vendor boot0 on
this board ran with other thresholds than the ones this module would write.
Keep both and resolve that first. If the page cannot be decoded, or no block
has the `00 4F 4F 42` mark, note it and go on: this step adds confidence, it
does not gate.

## 2. Baseline at level 0

```sh
cat /sys/class/mtd/mtdN/ecc_failures /sys/class/mtd/mtdN/corrected_bits
nanddump -s $OFF -l $LEN -f /root/L0.bin $M   # prints ECC corrected/failed
```

Expected: no ECC failure in the region.

## 3. Read the same pages at each level

```sh
for L in 1 2 3 4 5 6 7; do
	echo $L > $D/force_level
	cat $D/regs                       # "(level L)"
	nanddump -s $OFF -l $LEN -f /root/L$L.bin $M
	cmp /root/L0.bin /root/L$L.bin && echo "L$L data identical"
done
echo 0 > $D/force_level; cat $D/regs     # "(level 0)"
nanddump -s $OFF -l $LEN -f /root/L0b.bin $M && cmp /root/L0.bin /root/L0b.bin
```

Expected: the corrected-bit count changes from level to level (proof that the
writes act); levels without ECC failures return identical data; after
`force_level 0` the counts are back at the baseline. Failures at the outer
levels on fresh data are possible and only noted.

STOP if: identical counts at every level (writes without effect); data
differs at a level without ECC failure; level 0 after restore worse than the
baseline (power-cycle).

## 4. Restore paths

```sh
echo 5 > $D/force_level; rmmod ctnand_rr    # dmesg: "level 0 restored"
insmod ctnand_rr.ko probe_only=1 mtd=N; echo 7 > $D/force_level; reboot
```

Expected: unload restores; the reboot notifier restores and the board comes
back through the NAND SPL/U-Boot (if it boots from NAND). Since 0.2,
`echo b > /proc/sysrq-trigger` no longer leaves the level behind (the
restart handler restores it, step 8); whether the registers survive a warm
reset is shown with the rig's reset pin instead (answered on board #1: they
do, SPEC §5.3).

## 5. Enable

```sh
insmod ctnand_rr.ko mtd=N
nanddump -s $OFF -l $LEN -f /root/E.bin $M && cmp /root/L0.bin /root/E.bin
cat $D/stats
```

Expected: `read-retry enabled`; data unchanged; `sequences 0` on good pages.
Then read aged data (a whole old partition) with and without the module and
compare `ecc_failures`: with the module it must not be higher;
`recovered_at` shows which levels helped. `out_of_order`, `set_errors`,
`set_skipped` and `io_aborts` must stay 0.

## 6. U-Boot P6

`CONFIG_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY` defaults to y with
`CONFIG_NAND_SUNXI` once P6 is applied. Expected on the
console: `nand: H27UCG8T2ATR read-retry enabled (OTP copy 0, intact ff)`;
before the kernel, if retries happened, `nand: H27UCG8T2ATR read-retry was
needed for N page reads (0 write errors)`. Do this only after steps 1-5 have
passed with the Linux module: U-Boot has no `probe_only` mode and runs the
sequence on every boot.

With P17 the SPL runs the same OTP read and level-0 write at every boot,
before it reads U-Boot (console: `SPL: NAND read-retry level 0`); see
section 9.

## 7. Results: board #1, 2026-12-12

Chip `ad de 94 da 74 c4`, Debian kernel 6.12.121 armmp from a FEL RAM system,
mainline `sunxi_nand` with DMA, ECC BCH 40 bits per 1024 bytes. The regions
were freshly written (the same day): closed word lines, and the half-written
word lines described below. Raw data, tools and logs:
`scratch/mlc-integrity-2026-12-12/` on the bench PC.

| Step | Result |
|---|---|
| 1 | `OTP table valid (attempt 1, intact copies ff, using copy 0)`, no bus error, on four loads. `registers before 2f 3e 54 9e 34 3e 4a 94` = level 0 of the table (after a FEL U-Boot with P6). Table: L1 `39 43 58 95 3e 43 4e 8c`, L2 `37 48 52 94 3c 47 52 8a`, L3 `35 3d 4e 92 3a 3e 46 88`, L4 `31 3b 4c 8e 36 3c 44 85`, L5 `2a 39 4a 8c 2f 3b 42 84`, L6 `20 37 48 89 25 3a 40 7f`, L7 `16 21 36 7d 1b 21 2c 73` |
| 2, 3 | The writes act: the corrected-bit counts of the same pages change with every level and are back at the baseline after `force_level 0`. On complete word lines level 0 is the best level (0-10 bits per page); levels 1 and 2 are worse than level 0 (at level 2 some complete upper pages are uncorrectable), levels 3-6 read every complete page (up to 124 bits per page at level 6), level 7 fails on most of them. No level returned wrong data without an ECC failure. `regs` shows the level of the last read, i.e. the previous value, directly after a write to `force_level` |
| 5 | Enabled (`probe_only=0`): pages that are uncorrectable at level 0 were recovered in every case, 15 of 15 sequences at the fourth retry (`recovered_at 0 0 0 15 0 0 0`), `exhausted`, `set_errors`, `set_skipped`, `io_aborts`, `out_of_order` all 0. Enabled below mlcguard (`unit_pages=2`), UBI and UBIFS for three sessions (DMA and PIO; 8000 files, 411-502 MiB read back four times, 142 MiB written): 0 wrong files; 3 sequences in one session, all recovered at the third retry, 0 in the two others |

What the uncorrectable pages were: not aged data. On this chip the pages
are the two halves of a word line, and the first page of an upper couple
(pages 4k, 4k+1, k ≥ 1) cannot be read at level 0 until the second one is
programmed (mlcguard's README, "Pairing on the H27UCG8T2ATR-BC"). Read at
every level, five such pages of a UBI and their lower partners (corrected
bits per page / worst 1024-byte step, `F` = uncorrectable):

| Level | half-written upper page | its lower partner |
|---|---|---|
| 0 | F | 78-152 / 15-26 |
| 1 | F | F |
| 2 | F | 35-75 / 8-16 |
| 3 | F (some steps) | 12-19 / 3-5 |
| 4 | 139-252 / 24-39 | 1-11 / 1-5 |
| 5 | 74-118 / 14-26 | 1-7 / 1-2 |
| 6 | 44-71 / 8-18 | 0-5 / 0-2 |
| 7 | 0-2 / 0-2 | 0-1 / 0-1 |

So the retry order of the table finds such a page at the first level that
works at all, level 4, with 23-39 bitflips in the worst step out of 40
correctable: read-retry alone is too thin a margin for half-written word
lines. The layer above must not leave them (mlcguard `unit_pages=2`);
read-retry then covers the newest upper couple of an open block, which is
weak at level 0 until more pages follow (up to 40 bitflips per step, one
uncorrectable read in a 500 MiB read-back without read-retry).

## 8. Restart and panic: the emergency restore (0.2; SPEC §5.3, §5.4)

What is tested: a restart (sysrq-b) or a panic while the chip is at a retry
level writes level 0 by polling the controller's registers, so that the
boot ROM boots afterwards; and ECC reads of the boot0 area no longer run
read-retry. Only reads run on the NAND; the chip's registers are volatile.

### Preconditions

- ctnand_rr 0.2 (`modinfo -F version ctnand_rr`), the board booting from its
  NAND (SPL and U-Boot with P6 there), serial console logged on the PC, the
  ESP32 rig with reset and the FEL button (rig pin 23, as the freeze tools
  use it), the power switch at hand.
- `dmesg | grep 'emergency restore'` shows
  `emergency restore ready: NFC CTL 00000301, CE0, R/B 0` (Cubietruck
  overlay: `nand@0`, `allwinner,rb = <0>`). If it says `unavailable`: STOP,
  nothing below applies; keep the line.
- Nothing writes to the NAND during a cycle (stop writers; `sync` before
  every event). sysrq-b and panic are unclean shutdowns; UBIFS and
  mlcguard are made for that, as for a power cut.
- Reading the registers after a reset without anything else touching them:
  hold the FEL button through the reset, so that the boot ROM stays in FEL
  without a NAND read, then on the PC
  `python3 tools/fel-nandstate.py --rr` (scratch/freeze-2026-12-12; its
  read side is validated, never use `--unsafe-set`). It sends `FFh` first
  (does not change the registers) and names the row of board #1's table;
  on another board compare with that board's `$D/table`. Note: `37h` shows
  the values in use since the chip's last read (section 7), which is why
  the emergency restore reads one page after writing level 0. A plain
  reset that shows the SPL banner is the decisive check.
- `D=/sys/kernel/debug/ctnand_rr`. `/proc/sysrq-trigger` works for root
  whatever `kernel.sysrq` says.

### 8a. The polled path on the real controller, without a reset

```sh
modprobe -r ctnand_rr; modprobe ctnand_rr probe_only=1 readback=1
grep -E '^(mode|emergency)' $D/state   # probe_only; ready (NFC CTL 00000301, R/B 0), tracked level 0
echo 1 > $D/emergency_restore; dmesg | tail -n 1   # "debugfs: chip at level 0, nothing to restore"
for L in 1 2 3 4 5 6 7; do
	echo $L > $D/force_level
	echo 1 > $D/emergency_restore || echo "FAILED at level $L"
	dmesg | tail -n 1      # "debugfs: chip was at level L; level 0 written in N us; read back 2f 3e 54 9e 34 3e 4a 94 (level 0)"
	cat $D/regs            # "(level 0)", read through the driver
done
grep '^last' $D/state
```

Expected: every write returns without error; N in the low hundreds of µs;
no `controller was busy`/`chip was busy` (the chip is claimed); the
read-back is level 0 of the table, and `regs` agrees. This is the first
time the controller is driven through its registers by this code (SPEC
§9.3).

STOP if: a write fails (`EIO`, `ETIMEDOUT`, `EBUSY`), `FAILED` in dmesg, or
a read-back that is not level 0. Then `echo 0 > $D/force_level` (the
driver's path), keep `dmesg` and `state`, power-cycle, report.

### 8b. sysrq-b and panic at a known level

```sh
modprobe -r ctnand_rr; modprobe ctnand_rr probe_only=1
echo 6 > $D/force_level
nanddump -q -l 8192 -f /dev/null /dev/mtd1   # one read at level 6: the chip uses it now
sync
# PC: press and hold FEL (rig pin 23); then on the board:
echo b > /proc/sysrq-trigger
```

The read matters: without it, `37h` would show the previous level even if
nothing restored level 0 (section 7), and the check below could not fail.

Expected on the console, before the reset:
`ctnand_rr: restart: chip was at level 6; level 0 written in N us; read back
2f 3e 54 9e 34 3e 4a 94 (level 0)`. The board comes up in FEL
(`lsusb` 1f3a:efe8); `fel-nandstate.py --rr` shows level 0. Release FEL,
plain rig reset: SPL banner, the system boots.

Then the same with a panic: `echo 4 > $D/force_level`, the read, `sync`,
hold FEL, `echo c > /proc/sysrq-trigger`. The product boots with `panic=10`: expect
`ctnand_rr: panic: chip was at level 4; level 0 written ...` right after
the panic, 10 s later `ctnand_rr: restart: chip at level 0, nothing to
restore` and the reset; FEL: level 0; plain reset: boots.

Then `panic=0` (no restart after a panic): `echo 0 >
/proc/sys/kernel/panic`, `echo 3 > $D/force_level`, the read, `sync`,
`echo c > /proc/sysrq-trigger`: the panic line as above, then the board stays halted
(or the hardware watchdog resets it if systemd armed it); reset it with
the rig while holding FEL: level 0; plain reset: boots.

Contrast (optional; shows that the check would see a failure): what the
module cannot cover. `echo 6 > $D/force_level`, read one page at that level
(`nanddump -q -l 8192 -f /dev/null /dev/mtd1`), `sync`, then the rig's
**reset pin** with FEL held: `--rr` is expected to show level 6. Recover
as `tools/level-bootrom.sh` does: `fel-install.sh --uboot-only` (P6 writes
level 0), then a plain reset.

### 8c. During a read-retry storm (the incident of 2026-12-12)

First that the boot0 area no longer retries (SPEC §5.4), with the module
as the product loads it:

```sh
modprobe -r ctnand_rr; modprobe ctnand_rr          # enabled, boot_blocks=4
systemd-run --unit=rrstorm sh -c 'while :; do nanddump --bb=dumpbad -q -f /dev/null /dev/mtd0; done'
sleep 30; grep -E '^(level|sequences|boot_area_skips)' $D/stats
```

Expected: `sequences` 0, `boot_area_skips` grows, `level` 0; dmesg shows
once `ECC read of page N in the boot0 area failed, not retried`.

Then the incident's load, made on purpose: `systemctl stop rrstorm;
modprobe -r ctnand_rr; modprobe ctnand_rr boot_blocks=0`, the same storm
(now every programmed spl page runs the whole sequence), plus a second
reader on a data partition so that the controller is busy with DMA page
reads at the event (`nanddump --bb=dumpbad -q -f /dev/null` of `boot-b`
in a loop). Per cycle, as in `tools/level-bootrom.sh`: 6-18 s of storm
(random), `sync`, hold FEL, `echo b > /proc/sysrq-trigger` (the SSH
command does not return), `fel-nandstate.py --rr`, release FEL, plain
reset, look for the SPL banner. Eight cycles with sysrq-b, then eight with
`echo c > /proc/sysrq-trigger` (panic=10).

Expected in every cycle: the console shows either `restart: chip was at
level K; level 0 written in N us ...` (K ≠ 0 in most cycles; `controller
was busy` and `chip was busy` may appear; N below 50000) or `chip at level
0, nothing to restore`; FEL `--rr` shows level 0; the plain reset boots.
Record per cycle: event, K, N, flags, `--rr` level, SPL banner.

STOP if: `FAILED` in a console line, `--rr` not level 0 after a covered
event, or no SPL banner. Keep the console log, recover with
`fel-install.sh --uboot-only`, report. A rig reset-pin event in the same
storm (optional contrast) is expected to leave K ≠ 0 in some cycles (SPEC
§5.3, residual risk).

Afterwards: `systemctl stop rrstorm`, the second reader stopped, the
module back as the product loads it (`modprobe -r ctnand_rr; modprobe
ctnand_rr`), `kernel.panic` back to 10.

Note for hwtest: `flash.rr-behaviour` (`rr.sh`) counts read-retry
sequences on spl; with 0.2 there are none unless the module is loaded
with `boot_blocks=0`.

## 9. The SPL (P17; SPEC §5.5)

The procedure is bench test T19 of the ctnand U-Boot repository
(`BENCH-TEST.md` there), because it needs that SPL on the NAND together with
its recovery patch P18. In short: leave the chip at levels 1 to 7 with
`force_level` (`probe_only=1`, one read at the level), expire the hardware
watchdog, and read the console. Expected wherever the boot ROM loads the
SPL: `SPL: NAND read-retry level 0`, then U-Boot from copy A, at every
level. Levels at which the boot ROM itself enters FEL (2 and 7 on the bench
board) are outside the SPL's reach; there FEL is the expected result.
