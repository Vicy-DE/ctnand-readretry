# SPEC — Read-retry for the SK Hynix H27UCG8T2ATR-BC

The one reference for the Linux module `ctnand_rr.ko`, the U-Boot patch P6
and its SPL part, the U-Boot patch P17 (§5.5).
Both run the same code for everything chip-specific: `hynix_rr.c` / `hynix_rr.h`
(identity, sequences as data, OTP table validation, level tracking and retry
accounting). Section numbers below are referred to from that code as "SPEC §n".

**Status: derived from source code, not yet validated on hardware.** SK Hynix
does not publish these commands. Everything here comes from the two
independent implementations V and R below; §11 lists what only a bench test
can show, and `BENCH-TEST.md` is that test.

Sources and abbreviations. V, VS and VT are files of Allwinner's `sunxi-nand`
BSP driver (the boot0 loader that shipped on these boards); L and U are the
unmodified upstream trees. Paths are those of the author's working tree:

| | Source |
|---|---|
| **V** | `repo/drivers/sunxi-nand-v12/lib/src/boot0/nfc_for_boot0.c` (Allwinner boot0, "mode 2, H27UCG8T2ATR") |
| **VS** | `repo/drivers/sunxi-nand-v12/lib/src/boot0/nand_simple_for_boot0.c` |
| **VT** | `repo/drivers/sunxi-nand-v12/lib/src/scan/nand_id.c` |
| **R** | Boris Brezillon, "[RFC PATCH 2/2] mtd: nand: add hynix specific initializer", 2014-02-24, <https://lists.openwall.net/linux-kernel/2014/02/24/621>; line numbers are those of the new file `nand_hynix.c` in that patch |
| **L** | `kernel/linux-6.12/drivers/mtd/nand/raw/` (the functions cited are identical in 6.12.121 and 6.18.38: checked against kernel.org) |
| **U** | `u-boot-2023.01/drivers/mtd/nand/raw/` |

The bus listings in this document can be regenerated from the code with
`make sequences` (`build-user/print_sequences otp_raw.bin` shows the level
values of a saved `otp_raw` blob). §12 describes how the tests hold the code
to these listings.

---

## 1. Chip, table geometry, registers

| Item | Value | Source |
|---|---|---|
| ID | `ad de 94 da 74 c4` | L `nand_ids.c:53-56` (`H27UCG8T2ATR-BC 64G 3.3V 8-bit`, `NAND_NEED_SCRAMBLING`, 8 KiB page, 2 MiB block, 640 B OOB, 40 bit/1 KiB); VT:266 (`ad de 94 da 74`); R `initializers[]` |
| Vendor read-retry type | `0x020708`: mode 2, 7 retry cycles, 8 registers | VT:266; decoded at V:1182-1184 |
| Levels | 8: level 0 = default, 1..7 = retry | V:1088 (`retry_count` 0..7), V:1128; R:114 (`read_retries = 8`) |
| Registers, in write order | `CC BF AA AB CD AD AE AF` | V:1220-1230; R:20 |

Binding conditions (both implementations): first 6 ID bytes equal, model name
starts with `H27UCG8T2ATR`, `NAND_NEED_SCRAMBLING` set, 8 KiB / 640 B / 2 MiB
geometry, no read-retry hook already installed. Linux additionally: one target,
on-host ECC, no continuous reads, controller driver `sunxi_nand`, `exec_op`
present.

## 2. Bus primitives and the complete opcode list

Notation: `CMD xx` = command latch cycle, `ADDR xx` = one address cycle,
`DOUT xx` = one data byte host→chip, `DIN n` = n bytes chip→host,
`WAIT` = wait for R/B# ready. Every address cycle in this document is
**one** cycle (V uses one: V:850, V:966, V:974). See §10 for R's two cycles.

Opcodes this code can send, and nothing else (`hynix_rr_op_allowed()`;
`hynix_rr_exec()` refuses everything else before it reaches a controller):

| Opcode | Use | Meaning (from the sources; Hynix does not publish it) |
|---|---|---|
| `FFh` | reset, OTP exit, start of a restore | standard RESET |
| `36h` | start of a parameter frame | Hynix "set parameter" (L `nand_hynix.c:14`) |
| `16h` | end of a parameter frame | Hynix "apply parameters" (L `nand_hynix.c:15`) |
| `17h`, `04h`, `19h` | OTP entry | vendor/RFC sequence, no public name |
| `00h` + 5 address cycles + `30h` | page read of row `0x200` only: the OTP page (§3), and an array read before the read-back of an emergency restore (§5.3) | standard READ PAGE |
| `38h` | OTP exit | vendor/RFC sequence |
| `37h` | register read-back: with `readback=1`, and after an emergency restore (§7, §5.3) | Hynix "get parameter" (V:797) |

The SPL part (P17, §5.5) also sends `90h` (READ ID, one address cycle `00h`,
6 bytes in), before anything of this table and outside `hynix_rr_exec()`:
it is the identification every NAND core sends first, and only the ID of §1
lets anything else follow.

**No program or erase command is ever sent**: not `80h`, `81h`, `85h`, `10h`,
`11h`, `15h`, `1Ah`, `60h`, `D0h`, `D1h`. The writes in this specification go
to volatile parameter registers, never to flash cells.

Commands added by the platform's NAND core, not by this code:
- Linux, only when the board has no R/B# line (`allwinner,rb` absent): every
  WAIT becomes `70h` + status reads + `00h` (L `nand_base.c:654-700`,
  `nand_soft_waitrdy()`). The Cubietruck DT overlay sets `allwinner,rb = <0>`,
  so this does not happen there.
- U-Boot, only without R/B#: after a reset, `70h` + status reads
  (U `nand_base.c:778-788`).

## 3. Reading the OTP table

### 3.1 Entry and transfer

| # | Bus cycles | Vendor | RFC |
|---|---|---|---|
| 1 | `CMD FF`, `WAIT` | V:956-960 | R:71 |
| 2 | `CMD 36`, `ADDR FF`, `DOUT 40` | V:962-970 (mode-2 values V:937-943) | R:72-73 |
| 3 | `ADDR CC` | V:972-978 | R:74 |
| 4 | `DOUT 4D` | V:980-986 | R:75 |
| 5 | `CMD 16` | V:988-992 | R:76 |
| 6 | `CMD 17` | V:993-996 | R:77 |
| 7 | `CMD 04` | V:997-1000 | R:78 |
| 8 | `CMD 19` | V:1001-1004 | R:79 |
| 9 | `CMD 00`, `ADDR 00 00 00 02 00`, `CMD 30`, `WAIT`, `DIN 2` (header) | V:1006-1029 | R:80-82 |
| 10 | `DIN 1024` (8 copies) | V:1036-1040 | R:85 |

Step 9 is a normal READ PAGE of row `0x200` (column 0, three row cycles). If
the chip did not enter OTP mode it reads array page 0x200 (block 2, page 0,
in the SPL area): a read, harmless, and the header check of §4 then fails.

### 3.2 Exit (always sent)

| # | Bus cycles | Vendor | RFC |
|---|---|---|---|
| 11 | `CMD FF`, `WAIT` | V:1065-1069 | R:101 |
| 12 | `CMD 38`, `WAIT` | V:1071-1075 | R:102 |

Both steps are sent after every OTP read, also when a step of §3.1 failed
(each exit step even if the other failed). R returns early without them when
the header is wrong (R:83-84); this specification does not.

### 3.3 Attempts

Up to 5 OTP reads until the table validates (V:1279-1285). After a valid
table, level 0 is written (§5.1).

A bus error (timeout, controller error) in an OTP read makes that attempt a
failed one, like an invalid table: the attempt stops at the failing
operation, the exit sequence of §3.2 is sent, and the next attempt follows.
Every attempt starts with `CMD FF`, `WAIT` (step 1), so a parameter frame
that the failed attempt left open is closed before step 2 opens the next one.
If the fifth attempt fails as well, the procedure ends after its exit
sequence. Worst case on a controller that fails every operation: 5 attempts
of three timed-out operations each.

Deliberate deviations from V in this procedure (each one is shown by
`test/vendor-equivalence/`):

1. **The OTP page is always read.** V's boot0 first looks for a saved copy
   of the table: `PHY_GetDefaultParam()` reads page 0 of blocks 8, 9, 10 and
   11 (first 1 KiB) and accepts the first one with spare bytes `00 4F 4F 42`
   whose 64 value bytes and 64 inverse bytes sum to `FFh` each (VS:325-355).
   If one is found, V uses it and neither reads the OTP page nor writes
   level 0 (VS:357-362); only otherwise does it run the OTP read (VS:363-367).
   This code never reads those blocks: the OTP page is the chip's own source,
   it is validated more strictly (§4), and with mainline layouts blocks 8-11
   hold other data. `BENCH-TEST.md` step 1b compares a surviving saved copy
   with the OTP table where one exists.
2. **Nothing is written without a valid table.** V writes in every case:
   `NFC_GetDefaultParam()` returns 0 also after five failed reads
   (V:1279-1302) and `NFC_SetDefaultParam()` follows unconditionally
   (VS:366-367), with whatever the last scan left in its table buffer, e.g. a
   level 0 with a wrong last register and all-zero retry levels. This code
   writes no level and leaves read-retry off (§8). Safer: a wrong level 0
   would shift the thresholds of every normal read.
3. **A bus error ends the attempt.** V ignores the result of every
   controller command in the OTP read (V:956-1075): after a timed-out `16h`
   it still sends `17h`, `04h`, `19h` into the open frame and reads page
   0x200 of the array instead of the OTP page; the header check then fails
   and the next attempt runs. This code does not continue an attempt past an
   error, but like V it uses the remaining attempts, so a single transient
   timeout does not cost read-retry for the whole boot.

## 4. Table layout and validation

Layout (V:1031, V:1042-1054, V:1128; R:83-91, R:36):

```
header   2 bytes: 08 08          (number of levels, number of registers)
copy j   bytes 128*j .. 128*j+127 of the 1024-byte block, j = 0..7:
           value[0..63]          value[8*L + r] = level L, register r (§1 order)
           inverse[0..63]        inverse[i] = ~value[i]
```

Validation rule (`hynix_rr_parse()`), in this order:

1. Header must be `08 08`. (V:1031-1034; R:83)
2. Copy j is **intact** iff `value[i] XOR inverse[i] == FFh` for all 64 bytes.
   For bytes this is the same as V's `value + inverse == FFh` (V:1049).
3. At least **two** copies must be intact. (V takes the first intact copy,
   V:1055-1058.)
4. All intact copies must be byte-identical.
5. The table must not be flat: at least one level differs from level 0.
6. The table used is the lowest intact copy.

Why stricter than V: the OTP is read without ECC. A single copy can pass rule 2
with a wrong value if a value bit and the same bit of its inverse flip together;
the parser test (`test/test_otp_parse.c`) finds such cases among random errors.
A wrong level 0 would shift the thresholds of every normal read. Rules 3-4 make
an undetected wrong table need two identical double errors. Rule 5 catches
e.g. all-zero values with all-FF inverses. R uses `(value | inverse) == FFh`,
requires all 8 copies to pass and uses copy 0 (R:88-111); its OR test accepts
pairs that are not inverses (e.g. `F0/FF`).

Any failure: read-retry is **not** enabled, nothing more is written (§8).

## 5. Levels

Level L (0..7) = row L of the table, written to the 8 registers in §1 order,
**one parameter frame per register** (V `_vender_set_param()` V:845-884,
called from `NFC_ReadRetry()` V:1125-1147):

```
for r in CC BF AA AB CD AD AE AF:
    CMD 36, ADDR r, DOUT value[8*L + index(r)]      V:849-856
    CMD 16                                          V:867-882
```

No reset and nothing else follows: in V, `cmd_done0` and `cmd_done1` are `FFh`
as the "not used" marker (V:842-843, tested at V:886 and V:902), not a reset
command. R and mainline's 1x-nm code use one frame for all eight registers
(`36h`, 8 × (address, data), `16h`: R:40-47; L `nand_hynix.c:107-139`); R also
reads status afterwards (R:49). Both forms are plausible for the chip; this
specification uses V's, which is what boot0 ran on these boards.

### 5.1 Who steps the levels

The NAND core of both Linux and U-Boot: on a page with an uncorrectable ECC
step it calls `setup_read_retry(1)`, re-reads, and so on up to
`read_retries - 1` = 7; after the page (recovered or not) it calls
`setup_read_retry(0)` (L `nand_base.c:3683-3716`, U `nand_base.c:2437-2470`).
Each page starts at level 0.

V's boot0 differs: the level is sticky per chip and the next failing page
starts at the last good level, wrapping modulo 8 (VS:183-224). Not used here.

Both glues pass the core's call to `hynix_rr_setup_read_retry()`, which tracks
the level in the chip and does not write a level again that the chip is known
to hold (the last write of that level completed, nothing written since). The
core's stepping 1, 2, …, 7, 0 never asks for the current level, so this does
not change any sequence above; it only saves the write when a read error left
the chip at level 1 and the next failing page starts before the restore of
§5.2 has run. Restores (§5.2) are never skipped.

After a failed register write the level counts as unknown, and the write may
have stopped inside a parameter frame. The next level the core asks for is
then written as `CMD FF`, `WAIT`, followed by the eight frames above: the
reset rule of §5.2, applied to the core's own next write. This covers the
core starting another retry before the module's restore has run (Linux) and
the patched `nand_do_read_ops()` returning to level 0 after a failed write
(U-Boot).

Directly after a valid OTP read, level 0 is written (V: `NFC_GetDefaultParam()`
then `NFC_SetDefaultParam()` with row 0, VS:366-367, V:1306-1327). This also
overwrites `CCh = 4Dh` from step 2 of §3.1. V does this write after an OTP
read that never validated as well, and skips it when it took the table from a
saved copy; see the deviations in §3.3.

### 5.2 Restoring the defaults

"Restore" = `CMD FF`, `WAIT`, then level 0 as above
(`hynix_rr_restore_defaults()`). The reset first ends a parameter frame that an
aborted write may have left open; without it the first register of the restore
would be lost (found by the model test).

| When | Linux module | U-Boot P6 |
|---|---|---|
| core aborts a retry (read error or failed write at a level ≠ 0) | work item restores as soon as the core releases the chip | core patched: `nand_do_read_ops()` returns to level 0 on every exit |
| unload | yes | — |
| reboot, halt, power-off, kexec | reboot notifier (priority 1, before MTD's own); for a reboot the restart handler checks again (§5.3) | — |
| before the kernel starts | — | `board_quiesce_devices()` |
| panic, `emergency_restart()`, sysrq-b | restart handler and panic notifier, polled register access (§5.3) | — |

The SPL (P17, §5.5) writes level 0 at every boot before it reads U-Boot, and
restores after every per-page retry sequence. V restores before leaving
boot0 (VS:443-448).

### 5.3 Restart and panic: the emergency restore

The registers keep their values through every warm reset: watchdog, reset
pin and `FFh` (measured on board #1, 2026-12-12); only a power cycle
restores the power-on values. If the SoC is reset while the chip is at a
retry level, the boot ROM cannot read boot0 (seen at level 2) and falls
back to FEL, on every warm reset, until something writes level 0 (U-Boot
P6 at NAND detection, or this module) or the power is cut.

The restore of §5.2 cannot run there: it needs `chip->lock` and the
controller lock, which a stopped CPU may hold in the middle of a retry
sequence, and sunxi's `exec_op()` sleeps (`readl_poll_timeout()`,
completions). Restart handlers and panic notifiers run with interrupts off
and the other CPUs stopped. So the module has a second path that needs
neither (`ctrr_pio.c`):

**Level tracking.** The module keeps the level the chip holds as far as it
knows (`ctrr.hw`, written only with the chip claimed): *unknown* is stored
before any operation that can change a register or mode (everything except
`FFh` and `37h`), followed by `wmb()` so that the store is complete before
the operation reaches the chip; the level is stored once its write
completed. A tracked level 0 therefore always means the registers hold
level 0; the emergency path then does nothing. Any other value, or a
stale one, costs at most a restore that was not needed. Tested at every
bus operation and page read of a retry workload (§12).

**Polled restore**, armed once the chip is bound with a valid table (also
with `probe_only`):

1. At bind the module maps the controller's register window a second time
   (sunxi_nand keeps its mapping private), takes chip select and R/B line
   from the device tree (`reg`, `allwinner,rb` of the chip node, as
   `sunxi_nand_chip_init()` does) and reads `NFC_CTL`, `NFC_TIMING_CTL`,
   `NFC_TIMING_CFG` as sunxi_nand set them for the chip. `CTL` must select
   that chip select and R/B pin with the controller enabled, outside DMA
   mode; otherwise, or without an R/B line, the path stays off and the
   module logs why (`state`: `emergency unavailable: ...`).
2. At a restart or panic, with a tracked level other than 0, everything is
   drawn from one budget of **50 ms**: every register access is charged
   1 µs, every poll step 1 µs of `udelay()`; no access is made past the
   budget. Steps (register use in §9.3):
   - NFC interrupts off;
   - let a command or a DMA page transfer of a stopped CPU end (up to
     20 ms); if the controller stays busy, reset it like `sunxi_nfc_rst()`
     and write the chip's timings back;
   - ECC, randomizer and DMA mode off, the chip selected, stale flags
     cleared;
   - let the chip end a program or erase (R/B high, up to 15 ms) before
     `FFh` could abort it; after that `FFh` is sent anyway: an aborted erase
     is recoverable, a boot ROM that cannot read boot0 is not;
   - level 0 exactly as in §5.2 (`hynix_rr_restore_defaults()`: `FFh`, the
     eight frames, the allow-list of §2);
   - one page read: the 2-byte read of row `0x200` of §3.1 step 9, outside
     OTP mode an array read of block 2, page 0. On board #1, `37h` directly
     after a write returned the values of the last read, not the ones just
     written (BENCH-TEST.md section 7); the read also makes the chip use
     level 0 before the reset;
   - `37h` read-back of the eight registers (§7). A failed read or
     read-back is reported but does not fail the restore.
3. One `pr_emerg` line says what was found and done, e.g.
   `ctnand_rr: restart: chip was at level 6; level 0 written in 196 us;
   read back 2f 3e 54 9e 34 3e 4a 94 (level 0)`, or the step that failed
   (`writing level 0 FAILED at "wait for R/B" ...`). An attempt that failed
   is not repeated (a panic followed by a restart waits at most once).

**Who calls it.**

| Path | Mechanism |
|---|---|
| `reboot`, `systemctl reboot`, `reboot -f` | reboot notifier (§5.2); then the restart handler finds level 0, or restores if the notifier failed |
| sysrq-b, `emergency_restart()` | restart handler: `machine_restart()` → `do_kernel_restart()`, priority 255 (before sunxi-wdt 128 and PSCI 129, which reset the SoC), returns `NOTIFY_DONE` |
| panic with `panic=N`, N ≠ 0 (the product sets `panic=10`) | panic notifier (after `panic()` stopped the other CPUs); later `emergency_restart()`, where the restart handler finds level 0 |
| panic with `panic=0` (Debian's default) | panic notifier. `panic()` never restarts then; the board is reset by the hardware watchdog, if armed, without a restart handler |
| oops without `panic_on_oops` | none at the oops. A task killed inside the NAND core keeps `chip->lock`; an orderly reboot then hangs in the MTD core (also without this module); sysrq-b still works (restart handler) |
| halt, power-off, kexec | reboot notifier (§5.2) |

**Not covered (residual risk).**

- A **hardware watchdog expiry** or the **reset pin** while the chip is
  at a retry level: no software runs before the reset, and the A20
  watchdog has no pretimeout interrupt. This includes every hang that
  never reaches `panic()` (e.g. both CPUs stuck with interrupts off, the
  class of the A20 freezes), and a crash kernel started by kdump (no
  notifiers, not used on this product). The window is the time the chip
  spends away from level 0: per page that needs read-retry, the retry
  sequence (up to 7 levels, a few milliseconds); the boot0 area no longer
  contributes (§5.4). System settings that turn detectable hangs into a
  panic before the watchdog fires narrow it (`kernel.panic_on_oops=1`,
  `kernel.softlockup_panic=1` with `kernel.watchdog_thresh` low enough that
  2 × thresh is below the hardware watchdog's timeout).
- The module's own **bind** (OTP read and first level-0 write, once per
  load, milliseconds): the polled path is armed after it.
- **No R/B line** in the device tree, a controller set-up that does not
  match it, or a mapping that fails: the path stays off (logged at bind).
- A restore that fails within the budget (controller wedged, R/B stuck
  low): logged; the chip stays at its level until a power cycle or the
  next U-Boot P6 that gets to run.
- In every uncovered case a **power cycle** restores the power-on values.
  If the boot ROM still loads the SPL at the level left behind, the SPL
  with P17 writes level 0 before it reads U-Boot (§5.5), and U-Boot with P6
  writes it again during NAND detection. If the boot ROM does not (levels 2
  and 7 on the bench board, §5.5), it enters FEL; a power cycle or a FEL-loaded U-Boot
  then helps.

### 5.4 No read-retry in the boot0 area

The first blocks of the chip hold the SPL in the boot ROM's boot0 format
(its own BCH code and scrambler seed): blocks 0-3, partition `spl` of the
ctnand-dt layout (`layout.json`), pages 0-1023. A Linux ECC read there
can never succeed, so every programmed page would run the whole retry
sequence for nothing and keep the chip away from level 0 most of the time
(the main source of long windows for §5.3).

The module wraps `ecc.read_page`/`read_subpage`, which get the page, and
sets `chip->read_retries` per page: 1 in the area, 8 elsewhere.
`nand_do_read_ops()` (L `nand_base.c:3683`) reads it after the read
returned, with the chip still claimed, and retries only while
`retry_mode + 1 < read_retries`. An ECC failure in the area therefore ends
exactly as without read-retry: the page counts as failed, the next page is
read, `-EBADMSG` at the end. (Failing `setup_read_retry()` instead would
make the core stop and return a short read.) Module parameter
`boot_blocks` (default 4; 0 = retry everywhere); debugfs `stats`
`boot_area_skips` counts the skipped pages, and the first one is logged.
Raw reads (`nanddump --noecc`, MEMREAD mode 2) never use read-retry; the
OTP read of §3 is not an ECC read and is not affected.

### 5.5 The SPL (U-Boot patch P17)

What a warm reset at a retry level does at the next boot, measured on the
bench board (2026-12-13, 15 resets, the level left behind read over FEL
first): at
level 0 the boot ROM loaded the SPL and the SPL loaded U-Boot (4 of 4); at
levels 3 and 4 likewise (4 of 4); at level 1 the boot ROM loaded the SPL in
both cases, but in one of them the SPL read neither U-Boot copy ("bad
(-74)") and stopped; at level 2 (3 of 3) and in one of two cases at level 7
the boot ROM did not load the SPL and entered FEL. Nothing after the boot
ROM can change the boot ROM's own reads. From the SPL on, P17 makes the
reads independent of the level the chip was left at.

`uboot/sunxi_nand_spl_hynix_rr.c`, which U-Boot's sunxi SPL NAND driver
(`sunxi_nand_spl.c`) includes and calls from two places:

1. **NAND init** (`nand_init()`), after the driver's own `CMD FF`, `WAIT`:
   READ ID (§2). Nothing follows unless the 6 bytes are those of §1.
2. The OTP read of §3, up to 5 attempts (§3.3), each table validated by
   `hynix_rr_parse()` (§4); then level 0 (§5.1). Bus cycle for bus cycle
   what P6's `hynix_rr_init_chip()` sends.
3. Then the 2-byte read of row `0x200` (§3.1 step 9; outside OTP mode an
   array read of block 2, page 0, in the SPL area), as the emergency
   restore does (§5.3): board #1 applies written registers at the next
   array read (BENCH-TEST.md section 7), and every read of U-Boot after it
   uses level 0.
4. Console: `SPL: NAND read-retry level 0`; or, with no valid table after 5
   attempts or a bus error in the level write or the read,
   `SPL: NAND read-retry off (<errno>)`. Then nothing more is sent. No
   level is written after an invalid table: the registers stay as the OTP
   entry left them, `CCh = 4Dh` and `FFh = 40h` (§8), exactly as P6 leaves
   them in U-Boot proper; whether that changes the reads is not known
   (§11). Another chip: nothing after READ ID, no message, the SPL reads as
   without P17.
5. **A page that ECC cannot correct** while U-Boot is read
   (`nand_read_buffer()`; not the probes of the configuration detection):
   for levels 1..7, the level (§5) and a new array read of the page, until
   one decodes. Then, recovered or not, a restore (§5.2: `FFh`, level 0).
   If no level decoded, the page is read once more at level 0, so that the
   driver's own handling (its seed-period check, as fixed by ctnand P14)
   finds the chip's page register as without P17. A recovered page:
   `SPL: NAND page <n> read at retry level <L>`.
6. Bus errors are bounded: every command waits at most the driver's
   100 000 polls for completion. A failed level write ends the sequence;
   the restore follows. A failed restore turns the per-page retry off.

The table buffer (1026 bytes) is in the SPL's BSS, which on sun7i is in
DRAM; both entry points run after DRAM init. About 1 KiB of SPL code.

Differences from P6, none of them in a sequence: READ ID instead of the NAND
core's ID table; no level tracking (the SPL never asks for the level the
chip holds); the restore after a retry sequence starts with `FFh` where
P6's core writes level 0 directly.

What the SPL does when it still loads no U-Boot copy (a NAND reset and a
second attempt, watchdog resets counted in the PMIC, then FEL) is ctnand
U-Boot patch P18, not part of this project.

## 6. Accounting (Linux debugfs `stats`)

The module observes each ECC page or subpage read (wrapping
`chip->ecc.read_page` / `read_subpage` without changing data or return
values) and each `setup_read_retry()` call. A sequence starts when the core
sets level 1.

| Counter | Meaning |
|---|---|
| `sequences` | pages that entered read-retry |
| `attempts` | reads at a retry level inside a sequence |
| `recovered`, `recovered_at 1..7` | sequences ended by a read without ECC failure, by level |
| `exhausted` | ECC failure at level 7 (the page is returned as `-EBADMSG`) |
| `io_aborts` | read error inside a sequence (the core stops at that level) |
| `set_errors`, `set_aborts` | failed register writes; those that ended a sequence |
| `set_skipped` | level writes not sent because the chip already held the level (§5.1; expected 0) |
| `stale_reads`, `stale_restores` | reads while left at a non-default level; restores by the module |
| `out_of_order` | core steps other than 0,1,…,7,0 (expected 0) |
| `boot_area_skips` | ECC failures in the boot0 area, not retried (§5.4) |

Invariant (tested): `sequences = recovered + exhausted + io_aborts + set_aborts`
when no sequence is open.

## 7. Register read-back (diagnostic, optional)

`CMD 37`, `ADDR r`, `DIN 1` per register (V `_vender_get_param()` V:806-827;
used by V for modes 0/1, and in commented-out debug code for mode 2,
V:1130-1169). Sent with the module parameter `readback=1`: before the OTP
read, after writing level 0 (a mismatch refuses enabling), and on reading
debugfs `regs`; and by the emergency restore (§5.3) after it wrote level 0
and read one page, so that its log line shows what the chip holds. Board #1
answered `37h` with the values of the table, but directly after a write
with those of the last read (BENCH-TEST.md section 7). Not part of the
U-Boot patch.

## 8. Failure behaviour

- Identity or precondition check fails: nothing is sent to the chip.
- Controller rejects an operation type in `exec_op(check_only)` (Linux): nothing
  is sent.
- No valid OTP table after 5 attempts (invalid tables, bus errors, or both), or
  a bus error while writing level 0: read-retry is not enabled,
  loudly logged (Linux: header, intact-copy mask, first bad byte per copy, hex
  dump of copy 0; debugfs `otp_raw` holds the raw 1026 bytes). No level is
  written after a failed OTP read (§3.3 deviation 2). Residue: step 2 of §3.1 wrote `FFh = 40h` and `CCh = 4Dh`. Whether
  `FFh`/`38h` returns these registers to their previous values is not
  documented; a power cycle does. The NAND keeps working without read-retry.

## 9. Mapping to the controllers

### 9.1 Linux, `sunxi_nfc_exec_op()`

Each operation of the tables above is one `nand_operation`; the core's parser
(L `nand_base.c:2515`, best-match since L:2477) matches it against sunxi's
patterns (L `sunxi_nand.c:1867-1895`) and `sunxi_nfc_exec_subop()` (L:1764-1858)
encodes one NFC command:

| Operation | `nand_op_instr`s | sunxi pattern | NFC_REG_CMD |
|---|---|---|---|
| `CMD c` | CMD | 1 | CMD1 |
| `CMD c, WAIT` | CMD, WAIT_RDY | 1 (no-R/B: CMD, then soft wait) | CMD1 + WAIT |
| `CMD 36, ADDR a, DOUT d` | CMD, ADDR(1), DATA_OUT(1) | 2 | CMD1 + ADR(1) + DATA + DIR |
| `ADDR a` | ADDR(1) | 1 | ADR(1) |
| `DOUT d` | DATA_OUT(1) | 2 | DATA + DIR |
| `CMD 37, ADDR a, DIN 1` | CMD, ADDR(1), DATA_IN(1) | 1 | CMD1 + ADR(1) + DATA |
| reset | `nand_reset_op()` | 1 | CMD1 + WAIT |
| READ PAGE | `nand_read_page_op()` | 1 | CMD1 + ADR(5) + CMD2(30h) + WAIT + DATA |
| `DIN 1024` | `nand_read_data_op()` | 1 | DATA |

Every sequence is supported by both the R/B# and the no-R/B# parser. Data
patterns allow 1024 bytes; the 1024-byte transfer fits exactly.

**Trap, avoided by construction:** `sunxi_nfc_exec_subop()` puts the first
command instruction it meets into CMD1, which the controller sends *before*
the address. An operation `[ADDR, DATA_OUT, CMD]` therefore reaches the chip
as command, address, data. The OTP entry's `ADDR CC`, `DOUT 4D`, `CMD 16` are
three separate operations here (as in V). Demonstrated in the QEMU test
(`simsunxi trapdemo=1`: the chip sees `16h` first).

Before sending anything, the module asks `exec_op(..., check_only=true)` for
every operation type it can send and refuses if one is rejected.

### 9.2 U-Boot, legacy `cmd_ctrl`

`CMD` and `ADDR` cycles go through `chip->cmd_ctrl()` with exactly one cycle
each and a flush (`NAND_CMD_NONE`); data through `write_buf()`/`read_buf()`;
reset and READ PAGE through `nand_reset_op()`/`nand_read_page_op()`
(`cmdfunc` = `nand_command_lp()`, U `nand_base.c:723-823`). Not used for
`36h`/address: `nand_command_lp()` sends two column cycles, and called with
`NAND_CMD_NONE` it latches `FFh` on sunxi (U `sunxi_nand.c:600-601`).

Bug fixed by P6: U `sunxi_nfc_cmd_ctrl()` (U `sunxi_nand.c:571-580`) tests `cmd_cycles--`
twice; for an address-only flush (zero command cycles) the second test sees
−1 and sends a stale CMD2. The OTP entry's step 3 is such a flush. Without
the fix the chip receives `00h` inside the parameter frame (shown by
`test/test_uboot_glue.c`).

### 9.3 Linux, emergency restore: the controller's registers (`ctrr_pio.c`)

Register offsets and bits as in L `sunxi_nand.c:32-158` (checked value by
value against the 6.12 source). Each operation is one command word, the
same `sunxi_nfc_exec_subop()` builds for the operation of §9.1
(L:1764-1858):

| Operation | NFC_REG_CMD | other registers |
|---|---|---|
| reset `FFh` | `SEND_CMD1` \| `FFh` \| `WAIT_FLAG` | |
| `CMD 16h` | `SEND_CMD1` \| `16h` | |
| `CMD 38h, WAIT` | `SEND_CMD1` \| `38h` \| `WAIT_FLAG` | |
| `CMD 36h, ADDR a, DOUT d` | `SEND_CMD1` \| `36h` \| `SEND_ADR` \| `ADR_NUM(1)` \| `DATA_TRANS` \| `DATA_SWAP_METHOD` \| `ACCESS_DIR` | `ADDR_LOW` = a, `ADDR_HIGH` = 0, `CNT` = 1, RAM0[0] = d |
| `CMD 37h, ADDR a, DIN 1` | `SEND_CMD1` \| `37h` \| `SEND_ADR` \| `ADR_NUM(1)` \| `DATA_TRANS` \| `DATA_SWAP_METHOD` | `ADDR_LOW` = a, `ADDR_HIGH` = 0, `CNT` = 1; then RAM0[0] |
| READ PAGE of row `0x200`, 2 bytes | `SEND_CMD1` \| `00h` \| `SEND_ADR` \| `ADR_NUM(5)` \| `SEND_CMD2` \| `WAIT_FLAG` \| `DATA_TRANS` \| `DATA_SWAP_METHOD` | `ADDR_LOW` = row bits 0-15 << 16 (column 0), `ADDR_HIGH` = row bits 16-23, `RCMD_SET` = `30h`, `CNT` = 2; then RAM0[0..1] |

Per operation: wait until `NFC_ST.CMD_FIFO_STATUS` is clear (as
`sunxi_nfc_wait_cmd_fifo_empty()`, L:318-330), clear `CMD_INT_FLAG`,
write the other registers, then `NFC_REG_CMD`; poll `CMD_INT_FLAG`
(as `sunxi_nfc_wait_events()` in polling mode, L:278-316): at most 5 ms for
an operation with `WAIT_FLAG`, 1 ms otherwise; clear it; read RAM0 for
`37h` and the page read. Before the first operation (§5.3 step 2): `NFC_INT` = 0; while
`CMD_FIFO_STATUS` or `STA` is set, wait up to 20 ms, then `NFC_RESET` as
`sunxi_nfc_rst()` (L:332-347, up to 1 ms) and the saved timings back;
`ECC_EN` and `RANDOM_EN` cleared in `NFC_ECC_CTL`; `NFC_CTL` = the saved
value without `RAM_METHOD` (as after `sunxi_nfc_select_chip()`,
L:415-444); `NFC_ST` flags cleared; wait up to 15 ms for
`NFC_ST.RB_STATE(rb)`. The OTP read (§3) is never sent this way.

`test/test_emergency.c` holds the command words to the bus cycles of
`hynix_rr_op_cycles()` through the same NFC model the QEMU test puts
behind sunxi's own encoder, and the register sequence to a register model
of the controller.

### 9.4 U-Boot SPL (P17)

The SPL writes the command words of §9.3 itself, through the driver's
`nand_exec_cmd()` (wait until the command FIFO is empty, clear
`CMD_INT_FLAG`, write `NFC_REG_CMD`, poll `CMD_INT_FLAG`; each wait at most
100 000 polls). `ADDR_LOW` holds the one address cycle (for the page read:
row `0x200` << 16, `ADDR_HIGH` = 0, `RCMD_SET` as the driver's
`nand_load_page()` sets it, `30h` in the low byte). In addition to §9.3:

| Operation | NFC_REG_CMD | other registers |
|---|---|---|
| READ ID: `CMD 90h, ADDR 00h, DIN 6` | `SEND_CMD1` \| `90h` \| `SEND_ADR` \| `ADR_NUM(1)` \| `DATA_TRANS` \| `DATA_SWAP_METHOD` | `ADDR_LOW` = 0, `CNT` = 6; then RAM0[0..5] |
| `ADDR CCh` (§3.1 step 3) | `SEND_ADR` \| `ADR_NUM(1)` | `ADDR_LOW` = CCh |
| `DOUT 4Dh` (step 4) | `DATA_TRANS` \| `DATA_SWAP_METHOD` \| `ACCESS_DIR` | `CNT` = 1, RAM0[0] = 4Dh |
| `DIN 1024` (step 10) | `DATA_TRANS` \| `DATA_SWAP_METHOD` | `CNT` = 1024; then RAM0[0..1023] |

`NFC_ECC_CTL` is written 0 at init and before every level write: a page read
that ECC could not correct returns with ECC and randomizer still enabled,
and the randomizer would scramble the data byte of a parameter frame.

## 10. Vendor, RFC and mainline compared

| | V (boot0, mode 2) | R (RFC 2014) | mainline 1x-nm (L `nand_hynix.c`) | this spec |
|---|---|---|---|---|
| chip | H27UCG8T2ATR (VT:266) | ID `ad de 94 da 74 c4` | JEDEC ID, `id[5]>>4 == 4` (L:371-405) | ID + model |
| registers | `CC BF AA AB CD AD AE AF` | same | same (1x-nm list) | same |
| OTP entry | FF; 36 FF=40, CC=4D; 16; 17 04 19 | same, but **2 address cycles** each (`FF 00`, `CC 00`: legacy `cmdfunc`) | FF; 36 38=52; 16; 17 04 19 | V |
| OTP page | 0x200, 2 + 1024 bytes | same | 0x21f/0x200, 784/528 bytes | V |
| table source | saved copy in blocks 8-11 if present, else OTP (§3.3) | OTP | OTP | OTP, always |
| validation | header 08 08; first copy with v+inv=FF | header; all 8 copies pass `(v\|inv)==FF`; copy 0 | majority of 8 copies | §4 |
| OTP exit | FF; 38 | FF; 38 | FF; 36 38=00 16; dummy read page 0 | V |
| level write | per register 36/a/d/16 | one frame, regs sent as 2 address cycles `r r`, then status | one frame | V |
| levels | 8 (sticky stepping) | 8 | from OTP | 8, core stepping |

V and R agree on every command byte, the register list, the OTP page, the
header, the layout and the exit. They differ in address cycle count (R's are
an artefact of the legacy `cmdfunc`; with two cycles `FF 00` the RFC can only
have worked if the chip takes the first address cycle), in the validation rule
and in the framing of level writes. Mainline's 1x-nm sequence is a different
chip generation and is not used.

## 11. What only the bench can show

- That the chip accepts the sequence: the header reads `08 08` and the copies
  validate.
- Whether `37h` read-back works on this chip, and whether the power-on register
  values equal level 0 of the table.
- That level writes take effect (fewer errors on aged pages at some level,
  or a different bit-error count on a known page).
- Whether `FFh` resets the parameter registers; whether they survive a warm
  reset (BENCH-TEST step 4). Answered on board #1: they survive both.
- That the emergency restore (§5.3) drives the real controller as §9.3
  says, from a restart and from a panic, and that the boot ROM then boots
  (BENCH-TEST step 8).
- Real ECC behaviour: which levels recover which pages, and the time cost.
- That the SPL (§5.5) boots at every level at which the boot ROM still loads
  it (ctnand U-Boot BENCH-TEST.md, T19).
- What `CCh = 4Dh`, which the OTP entry leaves when no level 0 follows (an
  invalid table, §8), does to normal reads. Never seen so far: every OTP
  read on the bench validated.

## 12. How the code is held to this specification

- `hynix_rr_exec()` is the only path to a controller and passes nothing
  outside the allow-list of §2 (`test/test_retry_model.c` checks that
  program, erase and other foreign opcodes are refused).
- `test/test_retry_model.c` and `test/test_uboot_glue.c` compare the OTP read
  with the vendor sequence written out by hand from V, cycle by cycle, on a
  strict bus model of the chip (`test/hynix_model.c`) that counts every
  unexpected cycle and every program or erase opcode.
- Wire traces: `test/test_wire_trace.c` (core and U-Boot glue, with and
  without R/B#) and the QEMU test (Linux glue through the real NAND core and
  sunxi's operation encoding) print every bus cycle of a fixed list of
  scenarios, including bus errors at every position of the OTP read. The
  output must equal `test/wire_trace.golden` and `test/qemu/wire_trace.golden`
  byte for byte, so a changed sequence cannot pass unnoticed.
- `test/test_emergency.c`: the emergency restore of §5.3 on a register
  model of the controller (`test/nfc_emu.c`) in front of the chip model:
  the command words of §9.3, a clean restore cycle by cycle, faults (busy,
  stuck and reset controller, DMA state left behind, busy chip, R/B stuck,
  commands that never complete or are slow), every budget, random fault
  combinations (the restore never takes longer than its budget), and a
  stop at every bus operation and page read of a retry workload driven
  like the module (tracked level 0 always means level 0 in the chip,
  everything else is restored); on a chip model whose `37h` returns the
  values of the last read, the read-back still shows level 0.
- `test/test_spl_glue.c`: the SPL part (§5.5, `uboot/sunxi_nand_spl_hynix_rr.c`)
  included into a transcription of what it uses from U-Boot's
  `sunxi_nand_spl.c`, each command word through the NFC model to the chip
  model: from every level 0-7 the init sends READ ID, then exactly P6's
  cycles (compared with a run of `hynix_rr_init_chip()`), then the read of
  row `0x200`, and leaves level 0 in use; other IDs get READ ID only; an
  invalid table gets 5 OTP reads, each with its exit, and no level; a
  command that never completes, at every position: bounded, the exit always
  sent, read-retry on only with level 0 in use; a chip caught mid-operation
  takes nothing before `FFh`; the per-page retry for a page that decodes at
  level 1..7 or at none, cycle by cycle, and after a failed level write.
  The ctnand U-Boot repository runs the real driver with this file on a
  register model of the controller with ECC (`tests/spl-rr`).
- The QEMU test drives the same restore through the kernel's real restart
  and panic paths (sysrq-b with `chip->lock` held, panic with a stuck
  controller with `panic=-1` and `panic=0`, R/B stuck, reboot), and checks
  §5.4 on the boot0 area and the first page after it.
- `test/vendor-equivalence/` compiles V and VS unmodified against a mock
  controller and runs them and this code through the same scenarios on the
  same chip model. Every difference between the two bus traces must be
  explained by a deviation this document states (§3.3, §4, §5.1, §5.2).
- The models encode this document's reading of V and R. They cannot show what
  the real chip does; that is §11.
