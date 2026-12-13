# ctnand_rr — read-retry for the SK Hynix H27UCG8T2ATR-BC

The Cubietruck's 8 GB MLC NAND (SK Hynix H27UCG8T2ATR-BC, ID
`ad de 94 da 74 c4`) stores eight sets of read thresholds in an OTP page. When
a page has more bit errors than the ECC can correct, re-reading it with
another set often still succeeds ("read-retry"). Mainline Linux and U-Boot
have the retry loop but not this chip's commands, so they give up after the
first read.

This project adds the missing part twice, from one shared core:

- **`ctnand_rr.ko`**, an out-of-tree module for an *unmodified* distribution
  kernel (Debian 13 armmp 6.12; also builds for Armbian 6.18). It attaches to
  the chip after `sunxi_nand` has probed it and fills in the NAND core's
  `setup_read_retry` hook. A reset that hits the chip at a retry level would
  leave the boot ROM unable to read boot0 (the registers survive warm
  resets), so the module also writes level 0 back on restart and panic,
  by polling the controller's registers (SPEC §5.3), and never retries in
  the boot0 area, where Linux ECC cannot succeed (SPEC §5.4).
- **U-Boot patch P6** for U-Boot 2023.01, which does the same during NAND
  detection and writes the default thresholds back before the kernel starts.
- **U-Boot patch P17**, the SPL part (SPEC §5.5): the sunxi SPL writes the
  default level before it reads U-Boot, so that a warm reset that left the
  chip at a retry level no longer stops the boot in the SPL, and reads a
  page that ECC cannot correct at the other levels.

`SPEC.md` is the specification: every command sequence with its source, line
by line. `BENCH-TEST.md` is the procedure for the first run on hardware.

## Status

**Run on one board (2026-12-12, BENCH-TEST.md section 7):** the OTP table
reads and validates, the level writes act, and the enabled module recovered
every page that was uncorrectable at level 0. Those pages were half-written
word lines, not aged data: recovery of aged data, the restore paths (step 4),
the emergency restore on restart and panic (step 8) and U-Boot's P6 retry
loop on real failures are still unmeasured. SK Hynix
does not publish these commands; they were derived from Allwinner's boot0
source and a 2014 kernel RFC (SPEC, "Sources"). What has been done off the
bench:

| Check | Result |
|---|---|
| `make check`: parser, retry stepping, U-Boot glue, emergency restore, SPL part, wire traces | 185 215 checks pass (73 397 of them the emergency restore: faults, budgets, 16 176 cut points; 5 243 the SPL part); 63 traced scenarios (2818 bus cycles) equal the golden file |
| `make qemu-check`: the real module in the stock Debian 6.12.121 kernel on a simulated sunxi controller | main boot 138 checks; five restart/panic boots (sysrq-b with `chip->lock` held, panic with a stuck controller at `panic=-1` and `panic=0`, R/B stuck, reboot) 10 + 46 checks; no kernel warning; 4983 traced bus cycles equal the golden file |
| `make vendor-check`: Allwinner's boot0 code, compiled unmodified, against this code on the same chip model | 36 scenarios: 13 cycle-identical, 23 differ only by the deviations SPEC.md documents, 0 undocumented; comparator self-test 10/10 |
| `tools/build-kmod.sh`: module for 6.12.121 and 6.18.38, plain and `W=1` | 0 warnings; vermagic and all symbol CRCs match the Debian kernel; sparse (`C=2`) clean |
| `uboot/build-check.sh`: P6 and P17 on U-Boot 2023.01 | apply without fuzz; Cubietruck builds with the options default, on and off; 0 warnings in touched files; the SPL grows by 1 080 B (21 428 to 22 508 B on that configuration) |
| U-Boot's `checkpatch.pl` (2023.01, its `.checkpatch.conf`) on P17 | 0 errors, 0 checks, 2 warnings `PREFER_IF`: the `#if` around the stubs of the two entry points and around the `#include` of the glue, which must stay preprocessor conditionals (the glue does not compile without its option) |
| In the ctnand U-Boot build (`ctnand-rr-bc`, with its other SPL patches) | the SPL grows by 1 008 B; `tests/spl-rr` there runs the patched SPL driver on a controller model with a read-retry model of the chip: from every level 0-7 the SPL writes level 0 and loads U-Boot |

The simulated chip encodes this project's reading of the sources. It cannot
show what the real chip does; SPEC §11 lists what the bench test must answer.

Safety properties that hold by construction and are tested: nothing is sent
unless the chip's identity and geometry match; the code can only emit the
opcodes of SPEC §2, none of which programs or erases; a table that fails
validation leaves the NAND working exactly as before.

## Layout

| Path | Purpose |
|---|---|
| `SPEC.md` | sequences, OTP table, validation, levels, restore; with sources |
| `BENCH-TEST.md` | first hardware test: `probe_only`, levels on known pages, enable |
| `hynix_rr.c`, `hynix_rr.h` | portable core (Linux, U-Boot, tests): identity, sequences as data, opcode allow-list, table parser and validator, level tracking and accounting. No I/O of its own |
| `ctrr_pio.c`, `ctrr_pio.h` | emergency restore (SPEC §5.3, §9.3): the A10/A20 NAND controller driven by register polling with a time budget; portable, register access supplied by the caller |
| `ctnand_rr_main.c` | Linux glue: binding, locking, `exec_op`, hooks, restore, restart handler and panic notifier, boot0 area, debugfs |
| `uboot/nand_hynix_rr.c` | U-Boot glue: the same operations on the legacy `cmd_ctrl` interface |
| `uboot/P6-hynix-h27ucg8t2atr-read-retry.patch` | the U-Boot patch (generated by `uboot/mkpatch.sh`; `CONFIG_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY` defaults to y with `NAND_SUNXI`) |
| `uboot/sunxi_nand_spl_hynix_rr.c` | SPL glue (SPEC §5.5): level 0 at NAND init, per-page retry; included by U-Boot's `sunxi_nand_spl.c` |
| `uboot/P17-spl-hynix-h27ucg8t2atr-read-retry.patch` | the SPL patch, on top of P6 (generated by `uboot/mkpatch-spl.sh`; `CONFIG_SPL_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY` defaults to y with P6's option) |
| `uboot/build-check.sh` | applies P6 and P17 to a copy of U-Boot 2023.01 (the release tree is enough: it adds the NAND options itself) and builds it |
| `Kbuild`, `Makefile`, `dkms.conf` | module build; test entry points |
| `tools/build-kmod.sh` | builds the module against both kernels, checks warnings, exports and CRCs |
| `tools/print_sequences.c` | prints every bus cycle the code can send (`make sequences`) |
| `test/test_otp_parse.c` | table parsing and validation, including a randomised comparison with the vendor's rule |
| `test/test_retry_model.c` | sequences on a bus model of the chip; retry stepping through a transcription of the core's loop; probe failures; aborts |
| `test/test_uboot_glue.c`, `test/uboot_env.[ch]`, `test/uboot_shim/` | the U-Boot glue on transcriptions of U-Boot's `nand_command_lp()` and sunxi `cmd_ctrl` |
| `test/test_wire_trace.c`, `test/wire_trace.golden` | every bus cycle of 63 scenarios, compared with the recorded trace |
| `test/test_emergency.c`, `test/nfc_emu.[ch]` | the emergency restore on a register model of the controller with simulated time and faults; cut points of a retry workload |
| `test/test_spl_glue.c` | the SPL glue on a transcription of U-Boot's SPL driver, the NFC model and the chip model: init from every level, P6's cycles, refusals, bus errors at every position, a stuck chip, the per-page retry |
| `test/hynix_model.[ch]`, `test/sunxi_nfc_model.[ch]` | strict bus model of the chip; NFC command word → bus cycles |
| `test/vendor-equivalence/` | the vendor's boot0 read-retry code on a mock controller, run through the same scenarios as this code; every trace difference must be a deviation SPEC.md documents |
| `test/qemu/` | `simsunxi` (simulated sunxi controller with the chip model and a model of its registers), the guest's `/init`, the runner and its golden wire trace |

## Build and test

```sh
make check                     # all userspace tests (host gcc), a few seconds
make qemu-check                # the module inside QEMU, see below
make vendor-check              # bus traces against Allwinner's boot0 code
make sequences                 # what the code can put on the bus
tools/build-kmod.sh            # module for 6.12.121 and 6.18.38, with ABI check
uboot/mkpatch.sh && uboot/build-check.sh   # regenerate P6, apply to a copy, build
uboot/mkpatch-spl.sh <u-boot-2023.01>       # regenerate P17 (on top of P6; same bytes while its sources are unchanged)
```

On the target (native build): `make KDIR=/lib/modules/$(uname -r)/build CROSS_COMPILE=`,
or `dkms add . && dkms install ctnand_rr/0.2`.

### QEMU test

`make qemu-check` (= `test/qemu/run-rr-test.sh`) boots the stock Debian
`6.12.121+deb13-armmp` kernel in `qemu-system-arm -M virt` with an initramfs
holding `ctnand_rr.ko` and `simsunxi.ko`. `simsunxi` registers as the
`sunxi_nand` platform driver, uses sunxi's operation parsers and command
encoding verbatim, and feeds the resulting bus cycles to the chip model. The
guest loads the module in every mode (probe_only, enabled, six OTP variants,
wrong chip, late chip, no R/B# line, boot0 area, reboot) and checks it
through debugfs. Then one boot per restart/panic scenario (two CPUs): QEMU
has no sunxi NAND controller, so these use a test build of the module
(`CTRR_TEST_NFC_EMU`) that drives simsunxi's model of the controller
registers, handed over as platform data, instead of mapping the real one;
it is otherwise the same code. Kernel modules are only ever loaded inside
the guest.

Needed on the host: `qemu-system-arm`, an `arm-linux-gnueabihf-` cross
compiler, `fakeroot`, `cpio`, and in `$RIG` (default `../test/qemu`, the
project's power-cut test rig) the Debian packages unpacked by that rig's
`fetch-debs.sh` and `build-kdir.sh`: the kernel image, its headers prepared
for module builds, and a static busybox. `tools/build-kmod.sh` uses the same
headers plus the Armbian 6.18.38 header package.

### Changing a command sequence

The golden traces make any change of the bus traffic fail the tests. To
change one on purpose: update `SPEC.md` with the source for the change, then
`make golden` and `UPDATE_GOLDEN=1 make qemu-check`, and review the diff of
both golden files like code.

## Module parameters (read-only after load)

| Parameter | Default | Meaning |
|---|---|---|
| `mtd` | empty = first matching chip | MTD index or name of any partition on the chip (partitions lead to the master) |
| `probe_only` | 0 | 1 = read, validate and print the table, write level 0, do not install; enables `force_level` |
| `readback` | 0 | 1 = read the registers with `37h` before and after (SPEC §7); enables `regs` |
| `boot_blocks` | 4 | the first N erase blocks hold boot0-format data (partition `spl`): ECC reads there are not retried (SPEC §5.4); 0 = retry everywhere |

Binding is done from an MTD notifier, so the load order against `sunxi_nand`
does not matter. To load it at boot once the bench test has passed:
`echo 'softdep sunxi_nand post: ctnand_rr' > /etc/modprobe.d/ctnand_rr.conf`.

## debugfs `/sys/kernel/debug/ctnand_rr/`

| File | Content |
|---|---|
| `state` | mode, reason of a refusal, chip, OTP verdict and copies, level, boot0 area, emergency restore (ready or why not, tracked level, the last one) |
| `table` | the validated table, one row per level |
| `stats` | retry counters (SPEC §6) |
| `otp_raw` | raw 2 + 1024 bytes of the last OTP read |
| `force_level` | write a level and keep it (`probe_only=1` only) |
| `emergency_restore` | write 1: run the restart/panic restore now, with the chip claimed (`probe_only=1` only; BENCH-TEST step 8) |
| `regs` | the eight registers, read now (`readback=1` only) |

## Kernel interfaces used

Exported symbols: `nand_reset_op`, `nand_read_page_op`, `nand_read_data_op`,
`nand_select_target`, `nand_deselect_target`, `register_mtd_user`,
`unregister_mtd_user`, `__get_mtd_device`, `__put_mtd_device`, plus generic
kernel services (mutex, workqueue, debugfs, reboot notifier,
`register_restart_handler`, `panic_notifier_list`, `platform_get_resource`,
`ioremap`, `of_property_read_u32_index`). Fields and inline helpers of
`rawnand.h`/`mtd.h`: `chip->lock`, `chip->suspended`,
`chip->controller->lock`, `chip->controller->ops->exec_op` (what the core's
internal `nand_exec_op()` calls), `chip->ops.setup_read_retry`,
`chip->read_retries` (also set per page, SPEC §5.4),
`chip->ecc.read_page`/`read_subpage` (wrapped to observe the result; data
and return value pass through). No non-exported symbol is needed. The
emergency restore maps `sunxi_nand`'s register window a second time and
uses the register layout of `sunxi_nand.c` (SPEC §9.3).

## Known limits

- A hardware watchdog expiry or the reset pin while the chip is at a retry
  level cannot be covered in software (the A20 watchdog has no pretimeout),
  nor a hang that never reaches panic; then a power cycle restores the
  chip's defaults (SPEC §5.3). Restart, sysrq-b and panic are covered.
- The emergency restore needs the chip's R/B line in the device tree
  (`allwinner,rb`); without it, it stays off (logged).
- One chip, one target, controller driver `sunxi_nand` only; anything else is
  refused before a byte is sent.
- The boot ROM: if it cannot read boot0 at the level a reset left behind
  (levels 2 and 7 on the bench board), it enters FEL before any of this code runs.
  From the SPL on (P17) every level is covered.

## License

GPL-2.0-or-later (SPDX tags in every file; `GPL-2.0+` in the files that go
into U-Boot, following that project's convention).
