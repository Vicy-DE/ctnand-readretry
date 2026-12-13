// SPDX-License-Identifier: GPL-2.0+
/*
 * Read-retry for the SK Hynix H27UCG8T2ATR-BC in the sunxi NAND SPL (U-Boot
 * patch P17). sunxi_nand_spl.c includes this file at its end and calls the
 * two entry points; it uses that file's register helpers. "SPEC §n" is
 * SPEC.md of ctnand-readretry.
 *
 * The chip keeps its eight read-retry registers through every warm reset
 * (watchdog, reset pin, RESET FFh); only a power cycle restores them
 * (SPEC §5.3). A reset while Linux or U-Boot reads at a retry level leaves
 * the chip at that level, and the SPL may then read no U-Boot copy.
 *
 * - hrr_spl_init(), from nand_init() right after RESET FFh: READ ID; for
 *   this chip only: read the OTP table (SPEC §3, up to 5 attempts),
 *   validate it with hynix_rr_parse() (SPEC §4, the code of P6 and of the
 *   Linux module), write level 0 (SPEC §5) and read one page, so that the
 *   reads after it use level 0 (SPEC §5.3, §5.5).
 * - hrr_spl_retry(), from nand_read_buffer() for a page that ECC cannot
 *   correct: the page again at levels 1..7 until one decodes, then level 0
 *   restored (SPEC §5.1, §5.2: FFh, then level 0).
 *
 * Another chip: nothing is sent after READ ID, and the SPL reads as it did
 * without this file. No valid table: nothing is written after the OTP
 * reads, whose entry leaves CCh = 4Dh and FFh = 40h, as P6's does
 * (SPEC §8). The sequences are those of SPEC §3 and §5, as NFC command
 * words (SPEC §9.3, §9.4); no program or erase command can be sent.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */

#include "hynix_rr.h"

#define HRR_SPL_DIN	(NFC_DATA_TRANS | NFC_DATA_SWAP_METHOD)
#define HRR_SPL_DOUT	(HRR_SPL_DIN | NFC_ACCESS_DIR)
#define HRR_SPL_CMD(c)	(NFC_SEND_CMD1 | (c))
#define HRR_SPL_RESET	(HRR_SPL_CMD(HYNIX_RR_CMD_RESET) | NFC_WAIT_FLAG)
#define HRR_SPL_SETP	(HRR_SPL_CMD(HYNIX_RR_CMD_SET_PARAM) | NFC_SEND_ADDR | \
			 HRR_SPL_DOUT)
/* READ PAGE: 00h, 2 column and 3 row cycles, 30h, wait, data in */
#define HRR_SPL_READ	(HRR_SPL_CMD(HYNIX_RR_CMD_READ0) | NFC_SEND_ADDR | \
			 (4 << NFC_ADDR_NUM_OFFSET) | NFC_SEND_CMD2 | \
			 NFC_WAIT_FLAG | HRR_SPL_DIN)

struct hrr_spl_op {
	u32 cmd;	/* NFC_CMD */
	u8 addr;	/* one address cycle */
	u8 data;	/* one byte to the chip */
};

/* SPEC §3.1 steps 1-8 */
static const struct hrr_spl_op hrr_spl_otp_entry[] = {
	{ .cmd = HRR_SPL_RESET },
	{ .cmd = HRR_SPL_SETP, .addr = HYNIX_RR_OTP_REG_A,
	  .data = HYNIX_RR_OTP_VAL_A },
	{ .cmd = NFC_SEND_ADDR, .addr = HYNIX_RR_OTP_REG_B },
	{ .cmd = HRR_SPL_DOUT, .data = HYNIX_RR_OTP_VAL_B },
	{ .cmd = HRR_SPL_CMD(HYNIX_RR_CMD_APPLY) },
	{ .cmd = HRR_SPL_CMD(HYNIX_RR_CMD_OTP_1) },
	{ .cmd = HRR_SPL_CMD(HYNIX_RR_CMD_OTP_2) },
	{ .cmd = HRR_SPL_CMD(HYNIX_RR_CMD_OTP_3) },
};

/* SPEC §3.2, always sent */
static const struct hrr_spl_op hrr_spl_otp_exit[] = {
	{ .cmd = HRR_SPL_RESET },
	{ .cmd = HRR_SPL_CMD(HYNIX_RR_CMD_OTP_EXIT) | NFC_WAIT_FLAG },
};

static struct {
	struct hynix_rr_table t;
	u8 raw[HYNIX_RR_RAW_BYTES];	/* one OTP read; the SPL BSS is in DRAM */
	bool ok;			/* table valid, level 0 written */
} hrr_spl;

/*
 * One NFC command (SPEC §9.3): ADDR_LOW = @addr (one address cycle, or
 * column and row of a page read), CNT = @cnt; data out: the byte at @buf,
 * data in: @cnt bytes to @buf.
 */
static int hrr_spl_nfc(u32 cmd, u32 addr, u32 cnt, u8 *buf)
{
	int ret;

	writel(addr, SUNXI_NFC_BASE + NFC_ADDR_LOW);
	writel(cnt, SUNXI_NFC_BASE + NFC_CNT);
	if (cmd & NFC_ACCESS_DIR)
		writel(*buf, SUNXI_NFC_BASE + NFC_RAM0_BASE);
	ret = nand_exec_cmd(cmd);
	if (!ret && (cmd & (NFC_DATA_TRANS | NFC_ACCESS_DIR)) == NFC_DATA_TRANS)
		memcpy_fromio(buf, SUNXI_NFC_BASE + NFC_RAM0_BASE, cnt);
	return ret;
}

/*
 * @n operations of a table; stop at the first error unless @all. No table
 * holds a data-in operation, so nothing is written through the cast.
 */
static int hrr_spl_ops(const struct hrr_spl_op *op, int n, bool all)
{
	int ret = 0, r;

	for (; n--; op++) {
		r = hrr_spl_nfc(op->cmd, op->addr, 1, (u8 *)&op->data);
		if (!ret)
			ret = r;
		if (ret && !all)
			break;
	}
	return ret;
}

/* SPEC §3.1 step 9: READ PAGE of row 0x200, column 0, 2 bytes */
static int hrr_spl_read_row(u8 *buf)
{
	writel(0, SUNXI_NFC_BASE + NFC_ADDR_HIGH);
	writel((NFC_CMD_RNDOUTSTART << NFC_RANDOM_READ_CMD1_OFFSET) |
	       (NFC_CMD_RNDOUT << NFC_RANDOM_READ_CMD0_OFFSET) |
	       (NFC_CMD_READSTART << NFC_READ_CMD_OFFSET),
	       SUNXI_NFC_BASE + NFC_RCMD_SET);
	return hrr_spl_nfc(HRR_SPL_READ, HYNIX_RR_OTP_PAGE << 16,
			   HYNIX_RR_HDR_BYTES, buf);
}

/* SPEC §3: one OTP read into hrr_spl.raw; the exit is always sent */
static int hrr_spl_read_otp(void)
{
	int ret, r;

	ret = hrr_spl_ops(hrr_spl_otp_entry, ARRAY_SIZE(hrr_spl_otp_entry),
			  false);
	if (!ret)
		ret = hrr_spl_read_row(hrr_spl.raw);
	if (!ret)
		ret = hrr_spl_nfc(HRR_SPL_DIN, 0, HYNIX_RR_OTP_BYTES,
				  hrr_spl.raw + HYNIX_RR_HDR_BYTES);
	r = hrr_spl_ops(hrr_spl_otp_exit, ARRAY_SIZE(hrr_spl_otp_exit), true);
	return ret ? ret : r;
}

/*
 * SPEC §5: row @level of the table, one 36h/address/data + 16h frame per
 * register; with @restore FFh first (SPEC §5.2). ECC and randomizer off
 * for these raw transfers: a failed nand_read_page() leaves them on.
 */
static int hrr_spl_set_level(int level, bool restore)
{
	int i, ret = 0;

	writel(0, SUNXI_NFC_BASE + NFC_ECC_CTL);
	if (restore)
		ret = hrr_spl_nfc(HRR_SPL_RESET, 0, 0, NULL);
	for (i = 0; i < HYNIX_RR_REGS && !ret; i++) {
		ret = hrr_spl_nfc(HRR_SPL_SETP, hynix_rr_reg_addr[i], 1,
				  &hrr_spl.t.val[level][i]);
		if (!ret)
			ret = hrr_spl_nfc(HRR_SPL_CMD(HYNIX_RR_CMD_APPLY), 0, 0,
					  NULL);
	}
	return ret;
}

/* SPEC §5.5: from nand_init(), after RESET FFh */
static void hrr_spl_init(void)
{
	struct hynix_rr_parse_info info;
	u8 id[HYNIX_RR_ID_BYTES];
	int i, ret = -EBADMSG;

	hrr_spl.ok = false;
	writel(0, SUNXI_NFC_BASE + NFC_ECC_CTL);
	if (hrr_spl_nfc(HRR_SPL_CMD(NAND_CMD_READID) | NFC_SEND_ADDR |
			HRR_SPL_DIN, 0, sizeof(id), id) ||
	    !hynix_rr_id_matches(id, sizeof(id)))
		return;

	for (i = 0; ret && i < HYNIX_RR_OTP_ATTEMPTS; i++) {
		ret = hrr_spl_read_otp();
		if (!ret && hynix_rr_parse(hrr_spl.raw,
					   hrr_spl.raw + HYNIX_RR_HDR_BYTES,
					   &hrr_spl.t, &info))
			ret = -EBADMSG;
	}
	if (!ret)
		ret = hrr_spl_set_level(0, false);
	if (!ret)
		ret = hrr_spl_read_row(id);	/* the two bytes are not used */
	if (ret) {
		printf("SPL: NAND read-retry off (%d)\n", ret);
		return;
	}
	hrr_spl.ok = true;
	puts("SPL: NAND read-retry level 0\n");
}

/*
 * SPEC §5.5: the page at @offs did not decode. Read it at levels 1..7
 * until one decodes, then restore level 0. If none decodes, the page is
 * read once more at level 0, so that the caller finds it in the chip's
 * page register as without this retry. Returns the last nand_read_page().
 */
static int hrr_spl_retry(const struct nfc_config *conf, u32 offs, void *dest)
{
	int level, ret = -EIO;

	if (!hrr_spl.ok)
		return ret;
	for (level = 1; level < HYNIX_RR_LEVELS && ret < 0; level++) {
		if (hrr_spl_set_level(level, false) ||
		    nand_load_page(conf, offs))
			break;
		ret = nand_read_page(conf, offs, dest, conf->page_size);
	}
	if (hrr_spl_set_level(0, true))
		hrr_spl.ok = false;
	if (ret >= 0)
		printf("SPL: NAND page %u read at retry level %d\n",
		       offs / conf->page_size, level - 1);
	else
		nand_load_page(conf, offs);
	return ret;
}
