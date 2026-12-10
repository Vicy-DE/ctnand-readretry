// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * TEST ONLY: the U-Boot 2023.01 environment of uboot/nand_hynix_rr.c in
 * userspace, see uboot_env.h.
 */
#include <errno.h>
#include <string.h>

#include <linux/mtd/rawnand.h>

#include "uboot_env.h"

struct hm_chip ub_model;
struct hynix_rr_table ub_table;
struct nand_chip ub_chip;
bool ub_cmd_ctrl_patched = true;
unsigned int ub_selects;
bool ub_quiet;

/* sunxi_nand_chip state used by cmd_ctrl */
static struct {
	u32 addr[2];
	int addr_cycles;
	u8 cmd[2];
	int cmd_cycles;
	u32 rcmd_set;		/* NFC_REG_RCMD_SET, keeps its value */
} sn;

/* --- sunxi_nand.c, U-Boot 2023.01 ---------------------------------------- */

static void sunxi_nfc_cmd_ctrl(struct mtd_info *mtd, int dat, unsigned int ctrl)
{
	(void)mtd;
	if (dat == NAND_CMD_NONE && (ctrl & NAND_NCE) &&
	    !(ctrl & (NAND_CLE | NAND_ALE))) {
		u32 cmd = 0;

		if (!sn.addr_cycles && !sn.cmd_cycles)
			return;

		if (ub_cmd_ctrl_patched) {
			if (sn.cmd_cycles > 0)
				cmd |= SNFC_SEND_CMD1 | sn.cmd[0];
			if (sn.cmd_cycles > 1) {
				cmd |= SNFC_SEND_CMD2;
				sn.rcmd_set = sn.cmd[1];
			}
		} else {
			if (sn.cmd_cycles--)
				cmd |= SNFC_SEND_CMD1 | sn.cmd[0];
			if (sn.cmd_cycles--) {
				cmd |= SNFC_SEND_CMD2;
				sn.rcmd_set = sn.cmd[1];
			}
		}
		sn.cmd_cycles = 0;

		if (sn.addr_cycles)
			cmd |= SNFC_SEND_ADR | SNFC_ADR_NUM(sn.addr_cycles);

		snfc_run(&ub_model, cmd, sn.rcmd_set, sn.addr, 0, NULL, NULL);
		sn.addr[0] = 0;
		sn.addr[1] = 0;
		sn.addr_cycles = 0;
	}

	if (ctrl & NAND_CLE) {
		sn.cmd[sn.cmd_cycles++] = dat;
	} else if (ctrl & NAND_ALE) {
		sn.addr[sn.addr_cycles / 4] |= dat << ((sn.addr_cycles % 4) * 8);
		sn.addr_cycles++;
	}
}

static void sunxi_nfc_read_buf(struct mtd_info *mtd, u8 *buf, int len)
{
	u8 sram[SNFC_SRAM_SIZE];
	int offs = 0, cnt;

	(void)mtd;
	while (len > offs) {
		cnt = len - offs < SNFC_SRAM_SIZE ? len - offs : SNFC_SRAM_SIZE;
		snfc_run(&ub_model, SNFC_DATA_TRANS | SNFC_DATA_SWAP_METHOD, 0,
			 sn.addr, cnt, NULL, sram);
		if (buf)
			memcpy(buf + offs, sram, cnt);
		offs += cnt;
	}
}

static void sunxi_nfc_write_buf(struct mtd_info *mtd, const u8 *buf, int len)
{
	int offs = 0, cnt;

	(void)mtd;
	while (len > offs) {
		cnt = len - offs < SNFC_SRAM_SIZE ? len - offs : SNFC_SRAM_SIZE;
		snfc_run(&ub_model, SNFC_DATA_TRANS | SNFC_DATA_SWAP_METHOD |
			 SNFC_ACCESS_DIR, 0, sn.addr, cnt, buf + offs, NULL);
		offs += cnt;
	}
}

static void sunxi_nfc_select_chip(struct mtd_info *mtd, int cs)
{
	(void)mtd;
	if (cs >= 0)
		ub_selects++;
}

/* R/B# goes low after the command and high again: one WAIT on the bus */
static int dev_ready(struct mtd_info *mtd)
{
	struct hynix_rr_cycle w = { .type = HYNIX_RR_CY_WAIT };

	(void)mtd;
	hm_cycle(&ub_model, &w, NULL);
	return 1;
}

/* the chip delay of a board without R/B#: the same WAIT */
void udelay(unsigned long us)
{
	(void)us;
	dev_ready(NULL);
}

/* --- nand_base.c, U-Boot 2023.01 ----------------------------------------- */

void nand_wait_ready(struct mtd_info *mtd)
{
	ub_chip.dev_ready(mtd);
}

static u8 read_byte(struct mtd_info *mtd)
{
	u8 b;

	sunxi_nfc_read_buf(mtd, &b, 1);
	return b;
}

/* nand_command_lp(), the cases this code reaches */
static void nand_command_lp(struct mtd_info *mtd, unsigned int command,
			    int column, int page_addr)
{
	ub_chip.cmd_ctrl(mtd, command, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
	if (column != -1 || page_addr != -1) {
		int ctrl = NAND_CTRL_CHANGE | NAND_NCE | NAND_ALE;

		if (column != -1) {
			ub_chip.cmd_ctrl(mtd, column & 0xff, ctrl);
			ctrl &= ~NAND_CTRL_CHANGE;
			ub_chip.cmd_ctrl(mtd, (column >> 8) & 0xff, ctrl);
		}
		if (page_addr != -1) {
			ub_chip.cmd_ctrl(mtd, page_addr & 0xff, ctrl);
			ub_chip.cmd_ctrl(mtd, (page_addr >> 8) & 0xff, NAND_NCE | NAND_ALE);
			if (ub_chip.options & NAND_ROW_ADDR_3)
				ub_chip.cmd_ctrl(mtd, (page_addr >> 16) & 0xff,
					      NAND_NCE | NAND_ALE);
		}
	}
	ub_chip.cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);

	switch (command) {
	case NAND_CMD_RESET:
		if (ub_chip.dev_ready)
			break;
		udelay(ub_chip.chip_delay);
		ub_chip.cmd_ctrl(mtd, NAND_CMD_STATUS, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
		ub_chip.cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);
		while (!(read_byte(mtd) & 0x40))	/* nand_wait_status_ready() */
			;
		return;
	case NAND_CMD_READ0:
		ub_chip.cmd_ctrl(mtd, NAND_CMD_READSTART, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
		ub_chip.cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);
		/* fall through */
	default:
		if (!ub_chip.dev_ready) {
			udelay(ub_chip.chip_delay);
			return;
		}
	}
	nand_wait_ready(mtd);
}

int nand_reset_op(struct nand_chip *c)
{
	nand_command_lp(nand_to_mtd(c), NAND_CMD_RESET, -1, -1);
	return 0;
}

int nand_read_page_op(struct nand_chip *c, unsigned int page,
		      unsigned int offset_in_page, void *buf, unsigned int len)
{
	if (len && !buf)
		return -EINVAL;
	nand_command_lp(nand_to_mtd(c), NAND_CMD_READ0, offset_in_page, page);
	if (len)
		sunxi_nfc_read_buf(nand_to_mtd(c), buf, len);
	return 0;
}

int nand_read_data_op(struct nand_chip *c, void *buf, unsigned int len,
		      bool force_8bit)
{
	(void)force_8bit;
	if (!len || !buf)
		return -EINVAL;
	sunxi_nfc_read_buf(nand_to_mtd(c), buf, len);
	return 0;
}

int nand_write_data_op(struct nand_chip *c, const void *buf, unsigned int len,
		       bool force_8bit)
{
	(void)force_8bit;
	if (!len || !buf)
		return -EINVAL;
	sunxi_nfc_write_buf(nand_to_mtd(c), buf, len);
	return 0;
}

/* --- test set-up ---------------------------------------------------------- */

const u8 ub_good_id[8] = { 0xad, 0xde, 0x94, 0xda, 0x74, 0xc4, 0xad, 0xde };

void ub_setup(bool rb, bool scrambling, const u8 *id, bool corrupt)
{
	u8 otp[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];
	unsigned int j;

	hm_example_table(&ub_table, 0x58);
	hm_make_otp(otp, &ub_table);
	if (corrupt)
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			otp[2 + j * HYNIX_RR_COPY_BYTES + 64] ^= 0x10;
	hm_init(&ub_model, otp, ub_table.val[0]);
	ub_model.allow_generic = !rb;	/* status polling without R/B# */
	memset(&sn, 0, sizeof(sn));
	memset(&ub_chip, 0, sizeof(ub_chip));
	ub_chip.mtd.name = "H27UCG8T2ATR-BC 64G 3.3V 8-bit";
	ub_chip.mtd.writesize = 8192;
	ub_chip.mtd.oobsize = 640;
	ub_chip.mtd.erasesize = 0x200000;
	memcpy(ub_chip.id.data, id, 8);
	ub_chip.id.len = 6;
	ub_chip.options = NAND_ROW_ADDR_3 | (scrambling ? NAND_NEED_SCRAMBLING : 0);
	ub_chip.chip_delay = 200;
	ub_chip.cmd_ctrl = sunxi_nfc_cmd_ctrl;
	ub_chip.dev_ready = rb ? dev_ready : NULL;
	ub_chip.select_chip = sunxi_nfc_select_chip;
	ub_selects = 0;
}
