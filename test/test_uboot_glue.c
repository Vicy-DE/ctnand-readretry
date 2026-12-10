// SPDX-License-Identifier: GPL-2.0
/*
 * Test of uboot/nand_hynix_rr.c (the U-Boot side of P6) in userspace.
 *
 * Below the glue sit transcriptions of U-Boot 2023.01 code paths it uses:
 *  - nand_command_lp() (nand_base.c) for READ0 and RESET, and the
 *    nand_*_op() helpers on top of it;
 *  - sunxi_nfc_cmd_ctrl(), sunxi_nfc_read_buf(), sunxi_nfc_write_buf()
 *    (sunxi_nand.c), as patched by P6 and, for comparison, unpatched;
 * feeding the NFC emulator (sunxi_nfc_model.c) and the bus model.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <linux/mtd/rawnand.h>

#include "hynix_rr.h"
#include "hynix_model.h"
#include "sunxi_nfc_model.h"
#include "testutil.h"

static struct hm_chip model;
static struct hynix_rr_table table;
static struct nand_chip chip;
static bool cmd_ctrl_patched = true;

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

		if (cmd_ctrl_patched) {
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

		snfc_run(&model, cmd, sn.rcmd_set, sn.addr, 0, NULL, NULL);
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
		snfc_run(&model, SNFC_DATA_TRANS | SNFC_DATA_SWAP_METHOD, 0,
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
		snfc_run(&model, SNFC_DATA_TRANS | SNFC_DATA_SWAP_METHOD |
			 SNFC_ACCESS_DIR, 0, sn.addr, cnt, buf + offs, NULL);
		offs += cnt;
	}
}

static unsigned int selects;

static void sunxi_nfc_select_chip(struct mtd_info *mtd, int cs)
{
	(void)mtd;
	if (cs >= 0)
		selects++;
}

/* R/B# goes low after the command and high again: one WAIT on the bus */
static int dev_ready(struct mtd_info *mtd)
{
	struct hynix_rr_cycle w = { .type = HYNIX_RR_CY_WAIT };

	(void)mtd;
	hm_cycle(&model, &w, NULL);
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
	chip.dev_ready(mtd);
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
	chip.cmd_ctrl(mtd, command, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
	if (column != -1 || page_addr != -1) {
		int ctrl = NAND_CTRL_CHANGE | NAND_NCE | NAND_ALE;

		if (column != -1) {
			chip.cmd_ctrl(mtd, column & 0xff, ctrl);
			ctrl &= ~NAND_CTRL_CHANGE;
			chip.cmd_ctrl(mtd, (column >> 8) & 0xff, ctrl);
		}
		if (page_addr != -1) {
			chip.cmd_ctrl(mtd, page_addr & 0xff, ctrl);
			chip.cmd_ctrl(mtd, (page_addr >> 8) & 0xff, NAND_NCE | NAND_ALE);
			if (chip.options & NAND_ROW_ADDR_3)
				chip.cmd_ctrl(mtd, (page_addr >> 16) & 0xff,
					      NAND_NCE | NAND_ALE);
		}
	}
	chip.cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);

	switch (command) {
	case NAND_CMD_RESET:
		if (chip.dev_ready)
			break;
		udelay(chip.chip_delay);
		chip.cmd_ctrl(mtd, NAND_CMD_STATUS, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
		chip.cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);
		while (!(read_byte(mtd) & 0x40))	/* nand_wait_status_ready() */
			;
		return;
	case NAND_CMD_READ0:
		chip.cmd_ctrl(mtd, NAND_CMD_READSTART, NAND_NCE | NAND_CLE | NAND_CTRL_CHANGE);
		chip.cmd_ctrl(mtd, NAND_CMD_NONE, NAND_NCE | NAND_CTRL_CHANGE);
		/* fall through */
	default:
		if (!chip.dev_ready) {
			udelay(chip.chip_delay);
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

/* --- tests ---------------------------------------------------------------- */

static const u8 good_id[8] = { 0xad, 0xde, 0x94, 0xda, 0x74, 0xc4, 0xad, 0xde };

static void setup(bool rb, bool scrambling, const u8 *id, int corrupt)
{
	u8 otp[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];
	unsigned int j;

	hm_example_table(&table, 0x58);
	hm_make_otp(otp, &table);
	if (corrupt)
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			otp[2 + j * HYNIX_RR_COPY_BYTES + 64] ^= 0x10;
	hm_init(&model, otp, table.val[0]);
	model.allow_generic = !rb;	/* status polling without R/B# */
	memset(&sn, 0, sizeof(sn));
	memset(&chip, 0, sizeof(chip));
	chip.mtd.name = "H27UCG8T2ATR-BC 64G 3.3V 8-bit";
	chip.mtd.writesize = 8192;
	chip.mtd.oobsize = 640;
	chip.mtd.erasesize = 0x200000;
	memcpy(chip.id.data, id, 8);
	chip.id.len = 6;
	chip.options = NAND_ROW_ADDR_3 | (scrambling ? NAND_NEED_SCRAMBLING : 0);
	chip.chip_delay = 200;
	chip.cmd_ctrl = sunxi_nfc_cmd_ctrl;
	chip.dev_ready = rb ? dev_ready : NULL;
	chip.select_chip = sunxi_nfc_select_chip;
	selects = 0;
}

/* the vendor sequence (vendor :956-1075), WAITs where R/B# is checked */
static const struct { u8 type, byte; u16 len; } vendor[] = {
	{ HYNIX_RR_CY_CMD, 0xff, 0 }, { HYNIX_RR_CY_WAIT, 0, 0 },
	{ HYNIX_RR_CY_CMD, 0x36, 0 }, { HYNIX_RR_CY_ADDR, 0xff, 0 },
	{ HYNIX_RR_CY_DOUT, 0x40, 0 }, { HYNIX_RR_CY_ADDR, 0xcc, 0 },
	{ HYNIX_RR_CY_DOUT, 0x4d, 0 }, { HYNIX_RR_CY_CMD, 0x16, 0 },
	{ HYNIX_RR_CY_CMD, 0x17, 0 }, { HYNIX_RR_CY_CMD, 0x04, 0 },
	{ HYNIX_RR_CY_CMD, 0x19, 0 }, { HYNIX_RR_CY_CMD, 0x00, 0 },
	{ HYNIX_RR_CY_ADDR, 0x00, 0 }, { HYNIX_RR_CY_ADDR, 0x00, 0 },
	{ HYNIX_RR_CY_ADDR, 0x00, 0 }, { HYNIX_RR_CY_ADDR, 0x02, 0 },
	{ HYNIX_RR_CY_ADDR, 0x00, 0 }, { HYNIX_RR_CY_CMD, 0x30, 0 },
	{ HYNIX_RR_CY_WAIT, 0, 0 }, { HYNIX_RR_CY_DIN, 0, 2 },
	{ HYNIX_RR_CY_DIN, 0, 1024 },
	{ HYNIX_RR_CY_CMD, 0xff, 0 }, { HYNIX_RR_CY_WAIT, 0, 0 },
	{ HYNIX_RR_CY_CMD, 0x38, 0 }, { HYNIX_RR_CY_WAIT, 0, 0 },
};

static void test_enable_and_levels(void)
{
	unsigned int i, n = sizeof(vendor) / sizeof(vendor[0]);
	int l;

	setup(true, true, good_id, 0);
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(chip.setup_read_retry && chip.read_retries == 8, "installed, 8 levels");
	CHECK(model.violations == 0, "no violation (%s)", model.last_violation);
	CHECK(hm_level(&model, &table) == 0, "level 0 after init");
	for (i = 0; i < n && i < model.ncycles; i++)
		CHECK(model.log[i].type == vendor[i].type &&
		      model.log[i].byte == vendor[i].byte &&
		      model.log[i].len == vendor[i].len,
		      "cycle %u: %u/%02x/%u, vendor %u/%02x/%u", i,
		      model.log[i].type, model.log[i].byte, model.log[i].len,
		      vendor[i].type, vendor[i].byte, vendor[i].len);
	CHECK(model.ncycles == n + 8 * 4, "OTP read + level 0: %u cycles",
	      model.ncycles);

	for (l = 1; l < 8; l++) {
		CHECK(chip.setup_read_retry(&chip.mtd, l) == 0, "set level %d", l);
		CHECK(hm_level(&model, &table) == l, "chip at level %d", l);
	}
	CHECK(chip.setup_read_retry(&chip.mtd, 8) == -EINVAL, "level 8 refused");
	chip.setup_read_retry(&chip.mtd, 5);
	nand_hynix_rr_quiesce();
	CHECK(hm_level(&model, &table) == 0, "quiesce: level 0");
	CHECK(model.violations == 0 && model.program_erase == 0,
	      "clean bus (%s)", model.last_violation);
	CHECK(selects == 1, "quiesce selected the chip");
}

static void test_refusals(void)
{
	static const u8 other[8] = { 0xad, 0xde, 0x14, 0xa7, 0x42, 0x4a, 0, 0 };
	unsigned int i;

	setup(true, true, good_id, 1);
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(!chip.setup_read_retry && !chip.read_retries, "bad OTP: not installed");
	CHECK(model.otp_reads == 5 && model.commits == 5,
	      "bad OTP: 5 attempts, no level written");
	i = model.ncycles;
	nand_hynix_rr_quiesce();
	CHECK(model.ncycles == i, "quiesce after a refusal sends nothing");

	setup(true, true, other, 0);
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(!chip.setup_read_retry && model.ncycles == 0,
	      "other chip: silent, nothing sent");

	setup(true, false, good_id, 0);
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(!chip.setup_read_retry && model.ncycles == 0,
	      "no NAND_NEED_SCRAMBLING: nothing sent");

	setup(true, true, good_id, 0);
	chip.mtd.name = "H27UBG8T2BTR";
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(!chip.setup_read_retry && model.ncycles == 0,
	      "other model name: nothing sent");
}

static void test_no_rb(void)
{
	setup(false, true, good_id, 0);
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(chip.setup_read_retry, "no R/B#: installed");
	CHECK(model.violations == 0, "no R/B#: clean (%s)", model.last_violation);
	chip.setup_read_retry(&chip.mtd, 3);
	CHECK(hm_level(&model, &table) == 3, "no R/B#: level 3");
	nand_hynix_rr_quiesce();
	CHECK(hm_level(&model, &table) == 0, "no R/B#: quiesce");
}

/* Without the sunxi_nand.c part of P6 the address-only cycle (CCh) is
 * followed by a stale CMD2 and the OTP entry fails. */
static void test_unpatched_cmd_ctrl(void)
{
	cmd_ctrl_patched = false;
	setup(true, true, good_id, 0);
	nand_hynix_h27ucg8t2atr_rr_init(&chip);
	CHECK(model.violations > 0, "unpatched cmd_ctrl: protocol violation (%s)",
	      model.last_violation);
	CHECK(!chip.setup_read_retry, "unpatched cmd_ctrl: not installed");
	printf("  unpatched sunxi cmd_ctrl, first violation: %s\n",
	       model.first_violation);
	cmd_ctrl_patched = true;
}

int main(void)
{
	test_enable_and_levels();
	test_refusals();
	test_no_rb();
	test_unpatched_cmd_ctrl();
	return test_report("test_uboot_glue");
}
