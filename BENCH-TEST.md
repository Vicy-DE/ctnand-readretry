# BENCH-TEST — ctnand_rr on a Cubietruck

**This procedure has not been run yet.** The module has only been tested
against models (README "Status"); the first run of step 1 is the first time
these commands reach a real chip.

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
back through the NAND SPL/U-Boot (if it boots from NAND). Optional, with the
power switch at hand: same with `echo b > /proc/sysrq-trigger` instead of
`reboot` (no notifier) shows whether the registers survive a warm reset
(SPEC §11).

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
