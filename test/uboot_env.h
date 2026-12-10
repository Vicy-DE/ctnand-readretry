/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TEST ONLY: what uboot/nand_hynix_rr.c runs on in U-Boot 2023.01,
 * transcribed for userspace:
 *  - nand_command_lp() (nand_base.c) for READ0 and RESET, and the
 *    nand_*_op() helpers on top of it;
 *  - sunxi_nfc_cmd_ctrl(), sunxi_nfc_read_buf(), sunxi_nfc_write_buf()
 *    (sunxi_nand.c), as patched by P6 and, for comparison, unpatched;
 * feeding the NFC emulator (sunxi_nfc_model.c) and the chip's bus model
 * (hynix_model.c). One global chip, like the glue itself.
 */
#ifndef UBOOT_ENV_H
#define UBOOT_ENV_H

#include <linux/mtd/rawnand.h>

#include "hynix_rr.h"
#include "hynix_model.h"
#include "sunxi_nfc_model.h"

extern struct hm_chip ub_model;		/* the chip on the bus */
extern struct hynix_rr_table ub_table;	/* the table in its OTP page */
extern struct nand_chip ub_chip;
extern bool ub_cmd_ctrl_patched;	/* false: sunxi_nfc_cmd_ctrl() without P6 */
extern unsigned int ub_selects;		/* chip selections since ub_setup() */
extern bool ub_quiet;			/* drop the glue's console output */
extern const u8 ub_good_id[8];

/*
 * A freshly detected chip. @rb: the board has an R/B# line; @scrambling:
 * NAND_NEED_SCRAMBLING is set; @corrupt: every OTP copy fails its inverse
 * check.
 */
void ub_setup(bool rb, bool scrambling, const u8 *id, bool corrupt);

#endif
