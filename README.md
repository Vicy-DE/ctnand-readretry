# ctnand_rr — read-retry for the SK Hynix H27UCG8T2ATR-BC

Read-retry for the Cubietruck's 8 GB MLC NAND (ID `ad de 94 da 74 c4`), as an
out-of-tree module for an unmodified Debian 13 armmp 6.12 kernel (also builds
for Armbian 6.18) and as U-Boot 2023.01 patch P6. Both use the same core
(`hynix_rr.c`). `SPEC.md` is the specification, `BENCH-TEST.md` the first
hardware test.

Status: builds without warnings for 6.12.121 and 6.18.38; userspace tests and
a QEMU test with the real Debian kernel pass. **Never run on hardware.**

## Files

| File | Purpose |
|---|---|
| `SPEC.md` | sequences, OTP table, validation, levels, restore; with sources |
| `BENCH-TEST.md` | bench steps: probe_only, levels on known pages, enable |
| `hynix_rr.c`, `hynix_rr.h` | portable core (Linux, U-Boot, tests): sequences as data, opcode allow-list, parser/validator, accounting |
| `ctnand_rr_main.c` | Linux glue: binding, locking, exec_op, hooks, restore, debugfs |
| `Kbuild`, `Makefile`, `dkms.conf` | module build; `make check` runs the userspace tests |
| `tools/build-kmod.sh` | builds copies against the Debian 6.12.121 KDIR and the Armbian 6.18.38 headers (plain and W=1), checks warnings, exports, CRCs |
| `tools/print_sequences.c` | prints every bus cycle the code can send |
| `test/test_otp_parse.c` | unit test of table parsing and validation |
| `test/test_retry_model.c` | sequences against a bus model; retry stepping through a transcription of the core's loop; probe failures; aborts |
| `test/test_uboot_glue.c` | the U-Boot glue over transcriptions of U-Boot's `nand_command_lp()` and sunxi `cmd_ctrl` |
| `test/hynix_model.[ch]`, `test/sunxi_nfc_model.[ch]` | bus model of the chip; NFC command word → bus cycles |
| `test/qemu/` | test only: `simsunxi` (simulated sunxi controller with the Hynix model) and a QEMU run of the real module in the Debian 6.12.121 kernel |
| `uboot/P6-hynix-h27ucg8t2atr-read-retry.patch` | the U-Boot patch (generated); `CONFIG_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY` defaults to y with `NAND_SUNXI` |
| `uboot/nand_hynix_rr.c`, `uboot/mkpatch.sh`, `uboot/build-check.sh` | U-Boot glue, patch generator, apply-and-build check |

## Build and test

```sh
make check                               # userspace tests (host gcc)
tools/build-kmod.sh                      # module for 6.12.121 and 6.18.38
test/qemu/run-rr-test.sh                 # module in QEMU (needs the ctnand/test/qemu downloads)
uboot/mkpatch.sh && uboot/build-check.sh # regenerate P6, apply to a copy, build
make KDIR=/lib/modules/$(uname -r)/build # on the target; or: dkms add . && dkms install ctnand_rr/0.1
```

## Module parameters (read-only after load)

| Parameter | Default | Meaning |
|---|---|---|
| `mtd` | empty = first matching chip | MTD index or name of any partition on the chip (partitions lead to the master) |
| `probe_only` | 0 | 1 = read, validate, print the table, write level 0, do not install; enables `force_level` |
| `readback` | 0 | 1 = read the registers with `37h` before and after (SPEC §7); enables `regs` |

Binding is done from an MTD notifier, so the load order against `sunxi_nand`
does not matter. To load it at boot after the bench test, for example:
`echo 'softdep sunxi_nand post: ctnand_rr' > /etc/modprobe.d/ctnand_rr.conf`.

## debugfs `/sys/kernel/debug/ctnand_rr/`

`state` (mode, reason, chip, OTP verdict and copies, level), `table`, `stats`
(SPEC §6), `otp_raw` (raw 2 + 1024 bytes of the last OTP read),
`force_level` (probe_only only), `regs` (readback only).

## Kernel interfaces used

Exported: `nand_reset_op`, `nand_read_page_op`, `nand_read_data_op`,
`nand_select_target`, `nand_deselect_target`, `register_mtd_user`,
`unregister_mtd_user`, `__get_mtd_device`, `__put_mtd_device`, plus generic
kernel services (mutex, workqueue, debugfs, reboot notifier). Fields and
inline helpers of `rawnand.h`/`mtd.h`: `chip->lock`, `chip->suspended`,
`chip->controller->lock`, `chip->controller->ops->exec_op` (what the core's
internal `nand_exec_op()` calls), `chip->ops.setup_read_retry`,
`chip->read_retries`, `chip->ecc.read_page`/`read_subpage` (observed, not
changed in effect). No non-exported symbol is needed.
