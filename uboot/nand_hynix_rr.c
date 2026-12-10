// SPDX-License-Identifier: GPL-2.0+
/*
 * Read-retry for the SK Hynix H27UCG8T2ATR-BC (ID ad de 94 da 74 c4).
 *
 * The sequences, the OTP table layout and its validation are in hynix_rr.c,
 * which is shared with the Linux module ctnand_rr (see its SPEC.md). This
 * file only maps the operations onto the legacy raw NAND interface:
 * cmd_ctrl() for command and address cycles, read_buf()/write_buf() for
 * data, and the core's nand_*_op() helpers.
 *
 * nand_hynix_h27ucg8t2atr_rr_init() runs from hynix_nand_init(), i.e.
 * during nand_scan_ident(), with chip 0 selected and the controller still at
 * its initial (ONFI mode 0) timings. It reads and validates the table,
 * writes level 0 and installs setup_read_retry; nand_do_read_ops() then
 * steps through levels 1..7 on an uncorrectable page and returns to 0.
 * nand_hynix_rr_quiesce() writes level 0 again before Linux starts.
 */
#include <common.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/mtd/rawnand.h>
#include <linux/string.h>

#include "hynix_rr.h"

static struct {
	struct nand_chip *chip;		/* set when read-retry is installed */
	struct hynix_rr_table table;
	u8 raw[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];
	unsigned int sequences;		/* pages that needed a retry */
	unsigned int errors;		/* failed register writes */
} hrr;

/* tWB, then R/B# (or the chip delay when there is no R/B# line) */
static void hynix_rr_wait_ready(struct mtd_info *mtd)
{
	struct nand_chip *chip = mtd_to_nand(mtd);

	if (!chip->dev_ready) {
		udelay(chip->chip_delay);
		return;
	}
	ndelay(100);
	nand_wait_ready(mtd);
}

/*
 * One command cycle and/or one address cycle, then flush. Not cmdfunc():
 * nand_command_lp() sends two column cycles, and with NAND_CMD_NONE it
 * would latch FFh on sunxi_nand.
 */
static void hynix_rr_cycles(struct mtd_info *mtd, int cmd, int addr)
{
	struct nand_chip *chip = mtd_to_nand(mtd);

	if (cmd >= 0)
		chip->cmd_ctrl(mtd, cmd, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
	if (addr >= 0)
		chip->cmd_ctrl(mtd, addr, NAND_NCE | NAND_ALE | NAND_CTRL_CHANGE);
	chip->cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);
}

static int hynix_rr_uboot_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct nand_chip *chip = ctx;
	struct mtd_info *mtd = nand_to_mtd(chip);

	switch (op->type) {
	case HYNIX_RR_OP_RESET:
		return nand_reset_op(chip);
	case HYNIX_RR_OP_CMD:
		hynix_rr_cycles(mtd, op->cmd, -1);
		return 0;
	case HYNIX_RR_OP_CMD_WAIT:
		hynix_rr_cycles(mtd, op->cmd, -1);
		hynix_rr_wait_ready(mtd);
		return 0;
	case HYNIX_RR_OP_CMD_ADDR_DOUT:
		hynix_rr_cycles(mtd, op->cmd, op->addr);
		return nand_write_data_op(chip, &op->data, 1, false);
	case HYNIX_RR_OP_ADDR:
		hynix_rr_cycles(mtd, -1, op->addr);
		return 0;
	case HYNIX_RR_OP_DOUT:
		return nand_write_data_op(chip, &op->data, 1, false);
	case HYNIX_RR_OP_CMD_ADDR_DIN:
		hynix_rr_cycles(mtd, op->cmd, op->addr);
		return nand_read_data_op(chip, buf, op->len, false);
	case HYNIX_RR_OP_READ_PAGE:
		return nand_read_page_op(chip, op->page, 0, buf, op->len);
	case HYNIX_RR_OP_DIN:
		return nand_read_data_op(chip, buf, op->len, false);
	default:
		return -EINVAL;
	}
}

static int hynix_rr_setup_read_retry(struct mtd_info *mtd, int level)
{
	struct nand_chip *chip = mtd_to_nand(mtd);
	struct hynix_rr_io io = { .exec = hynix_rr_uboot_exec, .ctx = chip };
	int ret;

	if (level < 0 || level >= HYNIX_RR_LEVELS)
		return -EINVAL;
	if (level == 1)
		hrr.sequences++;
	ret = hynix_rr_write_level(&io, &hrr.table, level);
	if (ret)
		hrr.errors++;
	pr_debug("nand: read-retry level %d (%d)\n", level, ret);
	return ret;
}

static const char *hynix_rr_check(struct nand_chip *chip)
{
	struct mtd_info *mtd = nand_to_mtd(chip);

	if (chip->id.len < (int)sizeof(hynix_rr_chip_id) ||
	    memcmp(chip->id.data, hynix_rr_chip_id, sizeof(hynix_rr_chip_id)))
		return "";	/* another chip: stay silent */
	if (!mtd->name || strncmp(mtd->name, hynix_rr_model_prefix,
				  strlen(hynix_rr_model_prefix)))
		return "model name does not match";
	if (!(chip->options & NAND_NEED_SCRAMBLING))
		return "NAND_NEED_SCRAMBLING is not set";
	if (mtd->writesize != 8192 || mtd->oobsize != 640 ||
	    mtd->erasesize != 0x200000)
		return "unexpected geometry";
	if (!chip->cmd_ctrl)
		return "controller has no cmd_ctrl";
	if (chip->setup_read_retry || chip->read_retries)
		return "read-retry is already set up";
	return NULL;
}

int nand_hynix_h27ucg8t2atr_rr_init(struct nand_chip *chip)
{
	struct hynix_rr_io io = { .exec = hynix_rr_uboot_exec, .ctx = chip };
	struct hynix_rr_probe res;
	const char *why;
	int ret;

	why = hynix_rr_check(chip);
	if (why) {
		if (*why)
			printf("nand: H27UCG8T2ATR read-retry NOT enabled: %s\n", why);
		return 0;
	}

	memset(&hrr, 0, sizeof(hrr));	/* this chip from now on */

	ret = hynix_rr_init_chip(&io, hrr.raw,
				 hrr.raw + HYNIX_RR_HDR_BYTES,
				 &hrr.table, &res);
	if (ret) {
		printf("nand: H27UCG8T2ATR read-retry NOT enabled: %s (%d, %u attempts, header %02x %02x, intact copies %02x)\n",
		       ret == -EBADMSG ? hynix_rr_verdict_str(res.info.verdict) :
		       "bus error", ret, res.attempts, res.info.hdr[0],
		       res.info.hdr[1], res.info.intact_mask);
		return 0;	/* NAND works as before, without read-retry */
	}

	hrr.chip = chip;
	chip->setup_read_retry = hynix_rr_setup_read_retry;
	chip->read_retries = HYNIX_RR_LEVELS;
	printf("nand: H27UCG8T2ATR read-retry enabled (OTP copy %u, intact %02x)\n",
	       res.info.used_copy, res.info.intact_mask);
	return 0;
}

/* Before the OS starts: default thresholds for the boot ROM, SPL and Linux */
void nand_hynix_rr_quiesce(void)
{
	struct nand_chip *chip = hrr.chip;
	struct hynix_rr_io io = { .exec = hynix_rr_uboot_exec, .ctx = chip };
	struct mtd_info *mtd;
	int ret;

	if (!chip)
		return;
	mtd = nand_to_mtd(chip);
	chip->select_chip(mtd, 0);
	ret = hynix_rr_restore_defaults(&io, &hrr.table);
	chip->select_chip(mtd, -1);
	if (ret)
		printf("nand: read-retry: restoring the default level failed (%d)\n", ret);
	if (hrr.sequences || hrr.errors)
		printf("nand: read-retry was needed for %u page reads (%u write errors)\n",
		       hrr.sequences, hrr.errors);
}
