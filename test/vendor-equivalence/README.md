<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# Vendor equivalence: H27UCG8T2ATR read-retry, new code vs. Allwinner boot0

This test shows by simulation that the new read-retry code puts the same NAND
bus sequences on the wire as Allwinner's implementation for this chip. The new
code is the shared core `hynix_rr.c`, as called by the Linux glue, and the
U-Boot glue of patch P6. The vendor implementation is boot0 of
`sunxi-nand-v12`, read-retry mode 2 ("H27UCG8T2ATR"). The only exceptions are
deviations, and each one is shown and attributed below.

Abbreviations as in `SPEC.md`: **V** = `lib/src/boot0/nfc_for_boot0.c`,
**VS** = `lib/src/boot0/nand_simple_for_boot0.c` of the vendor tree.

## Result

36 scenarios, each run on the vendor code and on two builds of the new code
(`report.txt` has every trace difference, cycle by cycle):

| | core (Linux glue calls) | U-Boot glue (P6) |
|---|---|---|
| PASS (cycle-identical) | 13 | 13 |
| DOCUMENTED-DIFF (only deviations SPEC.md documents) | 23 | 19 |
| UNDOCUMENTED-DIFF | 0 | 0 |
| N/A (the U-Boot glue has no failing bus operation) | – | 4 |

There is **no unexplained residue and no undocumented difference**: every
difference is one of the rules D1-D8, each a deviation SPEC.md states with
its reason. D6-D8 were found by this test (first reported as U1-U3, see
[Deviations found by this test](#deviations-found-by-this-test)); SPEC.md
now documents them, and for D8 the new code was changed to keep the vendor's
robustness.

The OTP read and exit, the level-write framing, the address cycle count and
all 8 x 8 register values are cycle-identical to V. For the register values
that holds for 8 tables, including 00/7f/80/ff and wrapping "negative"
offsets (scenarios A1-A3, B1, C0, E1-E8).

## Running it

```
make                 # = make check: build, run, compare, self-test
make report          # check, then copy build/report.txt to report.txt
make VENDOR_DIR=/path/to/drivers/sunxi-nand-v12   # vendor tree on disk
```

`make check` is the single entry point (also `make vendor-check` in the
project's top directory). It fails if any scenario is UNDOCUMENTED-DIFF or
if the comparator's self-test misses one of its 10 mutated traces.
`make compare` and `make selftest` run the two halves alone; `STRICT=0`
reports undocumented differences without failing.

Needs gcc, GNU ld (`--wrap`), python3 (standard library only), and git and
network once. By default the vendor sources come from the public repo
<https://github.com/Vicy-DE/sunxi-nand-bsp-port> at the pinned commit
`3d1606772adab6cfde3b5c74b97e57d87b580a7b`, fetched into `build/vendor-src`.
`VENDOR_DIR` uses a local tree instead. Either way the eight files used must
match `vendor.sha256`. The vendor code (GPL-2.0) is compiled from there and is
never copied into this repository.

## Method

### Vendor side (`vendor_trace`)

- `nfc_for_boot0.c` and `nand_simple_for_boot0.c` are compiled **unmodified**
  (`-std=gnu89 -w`, 64-bit host).
- `vendor_shim.h` is pre-included. It includes the vendor's own `nfc.h` and
  then redefines only `__NFC_REG`, `NFC_READ_REG`/`NFC_WRITE_REG` and the
  `NFC_*_RAM_*` accessors. Every register and SRAM access then goes to a mock
  controller instead of `nand_io_base`. All offsets, bit names and types stay
  the vendor's.
- **Mock NFC** (`vendor_env.c`): a write to `NFC_REG_CMD` executes at once and
  sets `NFC_CMD_INT_FLAG`, which `_wait_cmd_finish()` polls and clears (write 1
  to clear). The command word is decoded into bus cycles in the controller's
  order:
  - `CMD1`, then `ADR_NUM+1` address bytes from `ADDR_LOW`/`ADDR_HIGH`.
  - Writes: `NFC_REG_CNT` data bytes from RAM0, `CMD2`, wait.
  - Reads: `CMD2`, wait, data into RAM0.

  The mock aborts on page/batch commands, `CMD3`/`CMD4` or DMA, which
  read-retry never uses. R/B# always reads ready.
- `NFC_Read()`, the controller driver's DMA/ECC page read, is renamed away at
  compile time. It is not read-retry code; both sides use the same harness
  page read instead (below).
- The 64-bit pointer casts the compiler reports (V:159, V:251, V:724) are in
  `_check_ecc`, the DMA page read and `NFC_Init`. None of them runs here, and
  the OSAL stubs they would call abort.
- Each scenario runs in a fresh `fork()`, so `RetryCount` and the OTP table
  start from their initial values.

| step | vendor call |
|---|---|
| init | `NFC_ReadRetryInit(0x020708)`, then `NFC_GetDefaultParam()` + `NFC_SetDefaultParam()` (the OTP branch, VS:366-367). A9/A10: `PHY_GetDefaultParam(0)`, as `BOOT_AnalyzeNandSystem()` calls it |
| set L | `NFC_ReadRetry(0, L, type)` (V:1081) |
| read | `PHY_SimpleRead()`, the retry loop of `_read_single_page()` (VS:189-225) |
| exit | `PHY_Exit()` → `PHY_SetDefaultParam()` (VS:442-448) |

### New side (`new_trace_core`, `new_trace_uboot`)

- **core**: `hynix_rr.c`, each operation expanded by `hynix_rr_op_cycles()`.
  This is what the Linux glue hands to `exec_op` (SPEC §9.1; the sunxi
  encoding itself is covered by the QEMU test). The calls are those of
  `ctnand_rr_main.c`:
  - init: `hynix_rr_init_chip()`
  - set: `hynix_rr_setup_read_retry()`
  - exit: `hynix_rr_restore_defaults()`
- **uboot**: `uboot/nand_hynix_rr.c` on the transcribed U-Boot 2023.01 paths
  and sunxi NFC model of `test/uboot_env.c`, board with R/B#:
  - init: `nand_hynix_h27ucg8t2atr_rr_init()`
  - set: `chip->setup_read_retry()`
  - exit: `nand_hynix_rr_quiesce()`

  It is linked with `--wrap=hm_cycle`, so every cycle passes the common bus
  layer.
- **read** runs the retry part of `nand_do_read_ops()` for one page,
  transcribed from U-Boot nand_base.c:2372-2470 (Linux has the same loop,
  SPEC §5.1). The U-Boot build adds P6's return to mode 0 after an aborted
  loop.

### Shared by both (`eq_common.c`)

- **Chip**: `test/hynix_model.c`, unchanged. Power-on registers are level 0.
- **Page read**: `C 00, A x5, C 30, W, I n`. The page decodes iff the eight
  registers hold row L of the chip's table and bit L of the page's
  good-level mask is set.
- **OTP noise** per read attempt.
- **Fault model**: the n-th `C 16` transaction of a step is not executed and
  the controller reports a timeout. On V's side, `_wait_cmd_finish()` times
  out; on the core side, `exec` returns `-ETIMEDOUT`.
- **Oracles** for both acceptance rules: V's (V:1031-1063) and SPEC §4's. They
  are written independently of both implementations and only feed the
  `# meta` lines.

### Comparison (`compare.py`)

1. The traces are split per step and tokenized: `OTP_READ` (the 25-cycle
   sequence of SPEC §3), `LEVEL` (8 frames `36 r v 16` in register order),
   `FRAME`, `OPEN-FRAME`, `RESET`, `PAGE_READ`.
2. A step with identical cycles needs no explanation.
3. Otherwise the vendor's tokens are transformed by the rules below. Each rule
   is a small edit conditioned **only on the vendor trace, the scenario facts
   and earlier steps**, never on the new trace.
4. If the result equals the new trace cycle for cycle, the difference is
   explained by the rules that fired. Anything left is reported as residue `R`.

For D4 both stepping policies are modelled: the vendor's step must equal the
sticky model and the new step must equal the core model. A step identical to
the vendor's where SPEC predicts a deviation is marked `!Dn`; that would mean
the deviation is missing. For E1-E8 the 8 x 8 register values are also
compared numerically against the OTP table.

`make selftest` mutates the new-code traces and checks that each mutation is
caught:

- one value changed
- two frames swapped
- an extra `16h`
- two address cycles
- `16h` before `CC/4D` (the exec_op trap)
- one frame for all eight registers (the RFC's framing)
- each of the deviations D2, D3, D4 removed (`!D2`, `!D3`, `!D4`)
- no second attempt after a timed-out `16h` (D8 removed)

10/10 are caught.

## Results per scenario

| id | scenario | core | uboot |
|---|---|---|---|
| A1 | OTP read, good table | PASS | PASS |
| A2 | OTP read, copy 0 corrupted (7 intact) | PASS | PASS |
| A3 | OTP read, reads 1-2 corrupted, read 3 good | PASS | PASS |
| A4 | OTP read, all copies bad on every read; exit | DOC (D7) | DOC (D7) |
| A5 | OTP read, only copy 3 intact; exit | DOC (D1) | DOC (D1) |
| A6 | OTP read, 2 intact copies that differ | DOC (D1) | DOC (D1) |
| A7 | OTP read, flat table (8 equal levels) | DOC (D1) | DOC (D1) |
| A8 | OTP read, header 08 07, copies intact | DOC (D7) | DOC (D7) |
| A9 | boot0 entry, no saved table in blocks 8-11 | DOC (D6) | DOC (D6) |
| A10 | boot0 entry, saved table in block 9 | DOC (D6) | DOC (D6) |
| A11 | all copies bad; page that needs level 2 | DOC (D7) | DOC (D7) |
| A12 | OTP read, entry 16h times out once (transient) | DOC (D8) | N/A |
| A13 | OTP read, every 16h times out; exit | DOC (D8, D7) | N/A |
| B1 | set levels 1..7, then 0 | PASS | PASS |
| B2 | set level 3 twice | DOC (D5) | DOC (D5) |
| B3 | level 2 write fails at its 2nd 16h, then level 3 | DOC (D3) | N/A |
| B4 | level 2 write fails at its 2nd 16h, then exit | DOC (D2) | N/A |
| C0 | page clean at level 0 | PASS | PASS |
| C1, C2, C3, C7 | page recovers at level 1, 2, 3, 7 | DOC (D4) | DOC (D4) |
| C8 | page never recovers | DOC (D4) | DOC (D4) |
| C9 | page A recovers at 3, then clean page B | DOC (D4) | DOC (D4) |
| C10 | page A recovers at 3, page B at 5 | DOC (D4) | DOC (D4) |
| C11 | page A recovers at 3, page B only at 1 | DOC (D4) | DOC (D4) |
| D1 | exit at level 0 | DOC (D2) | DOC (D2) |
| D2 | exit after a page that never recovered | DOC (D4, D2) | DOC (D4, D2) |
| E1-E8 | register values, 8 tables (example, edges 00/7f/80/ff/01/7e/81/fe, level 0 - 6L wrapping, rows crossing 7f/80 and ff/00, 4 random) | PASS, 64/64 each | PASS, 64/64 each |

The core and U-Boot traces are identical wherever both run.

## Deviations, explicitly

Cycle notation as in `test/wire_trace.golden`. `LEVEL n` = `C 36, A r, O v,
C 16` for r = CC BF AA AB CD AD AE AF, with v = row n.

**D1, stricter table acceptance** (SPEC §3.3, §4 rules 3-5). V accepts the
first copy whose bytes sum to FFh with their inverse. The new code needs at
least 2 intact, identical copies and a table that is not flat. Otherwise it
reads up to 5 times and does not enable read-retry.

- A5, single intact copy:
  - V: `OTP_READ, LEVEL 0`, and on exit `LEVEL 0`
  - new: `OTP_READ` x5, nothing on exit
- A6: V writes copy 0's level 0, `58 5b 4e 61 …` (AA = 4E, where copy 1 has
  5E); the new code refuses.
- A7, flat table: V writes level 0; the new code refuses.

**D2, FFh before a restore** (SPEC §5.2). D1 exit:

- V: `C 36 A cc O 58 C 16 …` (32 cycles)
- new: `C ff W C 36 A cc O 58 C 16 …` (34 cycles)

B4 shows why. After a level write that failed at its second `16h`, V's
restore starts with `36h` inside the open frame. The chip model counts 4
protocol violations and register CC is lost. The new code has 0.

**D3, FFh before the next level write after a failed one** (SPEC §5.1, §5.2).

- B3, the failed write, identical on both sides: `C 36 A cc O 54 C 16 C 36 A bf O 55`
- B3, the next level write:
  - V: `LEVEL 3`, which leaves CC at 54h instead of 52h (4 model violations)
  - new: `C ff W` + `LEVEL 3` (0 violations)

**D4, core stepping instead of V's sticky level** (SPEC §5.1; VS:189-225).

- C3, page good from level 3:
  - V: `PAGE, LEVEL 1, PAGE, LEVEL 2, PAGE, LEVEL 3, PAGE`, and the chip stays
    at level 3
  - new: the same, then `LEVEL 0`
- C11, the next page is good only at level 1:
  - V continues from 3: `PAGE, LEVEL 4, PAGE, … LEVEL 7, PAGE, LEVEL 0, PAGE,
    LEVEL 1, PAGE`, so the level wraps modulo 8
  - new: `PAGE, LEVEL 1, PAGE, LEVEL 0`
- C9: V reads the next clean page at level 3, the new code at level 0. The
  cycles are the same; only the step before differs.

**D5, no rewrite of a level the chip holds** (SPEC §5.1). B2, second "set 3":

- V: `LEVEL 3` again
- new: nothing (`set_skipped`)

## Deviations found by this test

The first runs of this test reported three differences SPEC.md did not
describe (then U1-U3). All three are about what the **vendor** does
differently. SPEC §3.3 now lists them as numbered deviations, and they are
the rules D6-D8 here.

**D6 (was U1), the OTP page is always read** (SPEC §3.3 deviation 1;
VS:325-363). boot0's `PHY_GetDefaultParam()` first reads page 0 of blocks 8,
9, 10 and 11 (1 KiB, `PAGE_READ 0x00800/1024` …) and accepts a page with
spare `00 4f 4f 42` and a valid value/inverse pair.

- A10, saved table in block 9: V neither reads the OTP nor writes level 0.
- The new code always reads the OTP: `OTP_READ, LEVEL 0`.

BENCH-TEST.md step 1b compares a surviving saved copy with the OTP table.

**D7 (was U2), nothing is written without a valid table** (SPEC §3.3
deviation 2, §8). `NFC_GetDefaultParam()` returns 0 after 5 failed reads
(V:1279-1302), and `NFC_SetDefaultParam()` follows unconditionally
(VS:366-367). The values are what the last scan left in
`hynix_read_retry_otp_value`.

- A4/A11 (every copy's inverse wrong at byte 6): V writes level 0 =
  `58 5b 5e 61 64 67 6a 00`, so register AF gets 00 instead of 6D. Levels
  1..7 are all-zero rows: in A11, V writes seven `00 x8` levels during the
  retry.
- A8 (header 08 07): V writes the intact copy's level 0 although every read
  failed its own header check.
- The new code writes nothing, and read-retry stays off.

**D8 (was U3), a bus error ends the attempt, not the procedure** (SPEC §3.3,
deviation 3). In A12 the entry's `16h` times out once.

- V ignores every `_wait_cmd_finish()` result in the OTP read (V:956-1075).
  It sends `17h 04h 19h` into the open frame, which the chip model counts as
  3 violations, then reads array page 0x200 instead of the OTP. Attempt 2
  succeeds:
  `RESET, OPEN-FRAME ff=40, A cc, O 4d, C 17, C 04, C 19, PAGE_READ 0x200/2,
  I 1024, RESET, C 38, W, OTP_READ, LEVEL 0`
- The new code stops the attempt at the failing operation, sends the exit,
  and uses the next attempt, with 0 violations:
  `RESET, OPEN-FRAME ff=40, A cc, O 4d, RESET, C 38, W, OTP_READ, LEVEL 0`
- When this test first ran, the new code gave up after the first exit and
  left read-retry off for the boot. It now keeps V's robustness (the
  remaining attempts) without V's blind continuation.
- A13, every `16h` times out: the new code makes 5 such attempts and writes
  nothing. V makes 5 blind attempts and then writes a level from whatever
  its table buffer holds, with the `16h` of each frame missing (D7; 19
  violations).

The U-Boot glue has no failing operation, so D8 cannot be exercised there.

## Deviations the brief listed that are not differences against V

- **Separate `16h` operations** (exec_op ordering trap, SPEC §9.1). V also
  sends `ADDR CC`, `DOUT 4D` and `CMD 16` as three controller commands. The
  OTP read is cycle-identical (A1); the merged form would be caught (selftest).
- **Address cycle count**: one cycle per register address, as in V; identical
  in every level write. The two-cycle form of the RFC (R) would be caught
  (selftest).
- **Level write framing**: one `36h … 16h` frame per register, as in V
  (the per-register loop of `_vender_set_param()`, V:845-884); identical.
  The RFC's single frame would be caught (selftest).

These are deviations from R and mainline, not from V.

**Register values.** For mode 2 neither side does arithmetic on the values.
V copies the OTP bytes (V:1125-1128); the signed offset plus clamping at
V:1100-1118 is only for modes 0/1. E3 proves no clamping happens: level 1 of
CC is `00 - 6 = fa`, not 00. E2 and E4 put 00, 7f, 80, ff and the 7f/80 and
ff/00 boundaries into every register position. All 512 values per variant are
identical to the OTP table on both sides.

## Limits

- The chip is the model of `test/hynix_model.c`, encoding SPEC's reading of V
  and R. Protocol violations show where V and the new code differ in what
  they ask of the chip, not what the real chip does (SPEC §11, BENCH-TEST.md).
- The page read is the harness's, identical on both sides, and so is the ECC
  outcome. Vendor ECC_LIMIT handling and the randomizer are not modelled.
- The mock NFC follows the documented command order. It is not checked
  against silicon here; the same order is what mainline sunxi_nand relies on.
- Not covered: the optional `37h` read-back (`readback=1`, off by default, not
  used by V in mode 2), boards without R/B# (status polling added by the
  platform, SPEC §2), a failing level write inside a read-retry sequence (the
  Linux work-item restore is covered by `test/test_retry_model.c`), and the
  Linux glue's sunxi encoding (QEMU test).
- 64-bit host: V's `__u32` casts of pointers are only in code that does not
  run here (see above).

## Files

| file | |
|---|---|
| `Makefile` | fetch/check vendor sources, build, run, compare |
| `vendor.sha256` | pins of the vendor files compiled or included |
| `vendor_shim.h` | pre-include: vendor `nfc.h` with the accessors redirected |
| `vendor_env.c` | mock NFC, OSAL stubs, page read for the vendor code |
| `vendor_trace.c` | scenario steps → vendor API, one process per scenario |
| `new_trace.c` | scenario steps → core / U-Boot glue (`-DVARIANT_UBOOT`) |
| `eq_common.[ch]` | scenarios, tables, OTP images, oracles, bus layer, page read |
| `compare.py` | tokenizer, deviation rules, verdicts, value check, selftest |
| `report.txt` | report of the last `make report` |
