// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ctrr_pio: the emergency restore of ctnand_rr, driving the A10/A20 NAND
 * controller by register polling. See ctrr_pio.h and SPEC §5.3, §9.3.
 *
 * References "sunxi :N" are line numbers of Linux 6.12
 * drivers/mtd/nand/raw/sunxi_nand.c, whose register use this follows.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

#include "ctrr_pio.h"

/*
 * Is @cfg, read from the controller at bind, a plausible selection of the
 * chip on chip select @cs with R/B pin cfg->rb? sunxi_nfc_select_chip()
 * (sunxi :415-444) sets EN, CE_SEL and RB_SEL on every operation; DMA mode
 * and the reset bit are only set inside an operation.
 */
int ctrr_pio_check_cfg(const struct ctrr_pio_cfg *cfg, unsigned int cs)
{
	if (cs > 7 || cfg->rb > 1)
		return -EINVAL;
	if (!(cfg->ctl & CTRR_NFC_EN) ||
	    (cfg->ctl & (CTRR_NFC_RESET | CTRR_NFC_RAM_METHOD)))
		return -EINVAL;
	if ((cfg->ctl & CTRR_NFC_CE_SEL_MSK) != CTRR_NFC_CE_SEL(cs) ||
	    (cfg->ctl & CTRR_NFC_RB_SEL_MSK) != CTRR_NFC_RB_SEL(cfg->rb))
		return -EINVAL;
	return 0;
}

/* Start a restore: nothing found yet, the whole of @budget_us left */
void ctrr_pio_init(struct ctrr_pio *p, const struct ctrr_pio_ops *ops,
		   void *ctx, const struct ctrr_pio_cfg *cfg,
		   unsigned int budget_us)
{
	memset(p, 0, sizeof(*p));
	p->ops = ops;
	p->ctx = ctx;
	p->cfg = *cfg;
	p->budget_us = budget_us;
	p->left_us = budget_us;
}

/* --- budgeted register access --------------------------------------------- */

static void charge(struct ctrr_pio *p, unsigned int us)
{
	p->left_us = p->left_us > us ? p->left_us - us : 0;
}

static u32 rd(struct ctrr_pio *p, unsigned int off)
{
	charge(p, 1);
	return p->ops->rd32(p->ctx, off);
}

static void wr(struct ctrr_pio *p, unsigned int off, u32 val)
{
	charge(p, 1);
	p->ops->wr32(p->ctx, off, val);
}

/*
 * Can @n more register accesses be made within the budget? Every run of
 * accesses without a poll in between asks first, and poll() asks before
 * each read and each delay, so no access is ever made past the budget.
 */
static bool afford(const struct ctrr_pio *p, unsigned int n)
{
	return p->left_us >= n;
}

/*
 * Poll @off until (value & @mask) == @want, for at most @cap_us of the
 * budget and never past its end. Each step costs 2 us: the read and a
 * 1 us delay.
 */
static int poll(struct ctrr_pio *p, unsigned int off, u32 mask, u32 want,
		unsigned int cap_us)
{
	unsigned int start = p->left_us;

	for (;;) {
		if (!afford(p, 1))
			return -ETIMEDOUT;
		if ((rd(p, off) & mask) == want)
			return 0;
		if (!afford(p, 1) || start - p->left_us >= cap_us)
			return -ETIMEDOUT;
		p->ops->delay_us(p->ctx, 1);
		charge(p, 1);
	}
}

/* Record the first step that failed, for the report */
static int fail(struct ctrr_pio *p, const char *step, int err)
{
	if (!p->failed)
		p->failed = step;
	return err;
}

static int out_of_budget(struct ctrr_pio *p)
{
	return fail(p, "time budget", -ETIMEDOUT);
}

/* --- operations ------------------------------------------------------------- */

/*
 * One hynix_rr operation as one NFC command, exactly as
 * sunxi_nfc_exec_subop() (sunxi :1764-1858) encodes the nand_operation that
 * ctnand_rr_main.c builds for it (SPEC §9.1): the first command in CMD1,
 * the address cycles in ADDR_LOW/HIGH, the second command of a read in
 * RCMD_SET, data through RAM0, R/B wait for FFh, 38h and the page read.
 * Only what the emergency restore sends is supported: the restore, the OTP
 * exit, the 2-byte page read and the 37h read-back (SPEC §9.3).
 */
int ctrr_pio_encode(const struct hynix_rr_op *op, struct ctrr_nfc_cmd *c)
{
	const u32 data = CTRR_NFC_DATA_TRANS | CTRR_NFC_DATA_SWAP_METHOD;

	memset(c, 0, sizeof(*c));
	switch (op->type) {
	case HYNIX_RR_OP_RESET:
		c->cmd = CTRR_NFC_SEND_CMD1 | HYNIX_RR_CMD_RESET | CTRR_NFC_WAIT_FLAG;
		return 0;
	case HYNIX_RR_OP_CMD:
		c->cmd = CTRR_NFC_SEND_CMD1 | op->cmd;
		return 0;
	case HYNIX_RR_OP_CMD_WAIT:
		c->cmd = CTRR_NFC_SEND_CMD1 | op->cmd | CTRR_NFC_WAIT_FLAG;
		return 0;
	case HYNIX_RR_OP_CMD_ADDR_DOUT:
		c->cmd = CTRR_NFC_SEND_CMD1 | op->cmd | CTRR_NFC_SEND_ADR |
			 CTRR_NFC_ADR_NUM(1) | data | CTRR_NFC_ACCESS_DIR;
		c->addr[0] = op->addr;
		c->cnt = 1;
		c->data = op->data;
		return 0;
	case HYNIX_RR_OP_CMD_ADDR_DIN:
		if (op->len != 1)
			return -EINVAL;
		c->cmd = CTRR_NFC_SEND_CMD1 | op->cmd | CTRR_NFC_SEND_ADR |
			 CTRR_NFC_ADR_NUM(1) | data;
		c->addr[0] = op->addr;
		c->cnt = 1;
		return 0;
	case HYNIX_RR_OP_READ_PAGE:
		/* 00h, column 0 (2 cycles), row (3 cycles), 30h, wait, data */
		if (!op->len || op->len > CTRR_PIO_MAX_DIN)
			return -EINVAL;
		c->cmd = CTRR_NFC_SEND_CMD1 | HYNIX_RR_CMD_READ0 |
			 CTRR_NFC_SEND_ADR | CTRR_NFC_ADR_NUM(5) |
			 CTRR_NFC_SEND_CMD2 | CTRR_NFC_WAIT_FLAG | data;
		c->addr[0] = (op->page & 0xffffu) << 16;
		c->addr[1] = (op->page >> 16) & 0xffu;
		c->rcmd = HYNIX_RR_CMD_READSTART;
		c->cnt = op->len;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * Reset a controller that stays busy, like sunxi_nfc_rst() (sunxi :332-347),
 * and write the chip's timings back.
 */
static int ctrr_pio_reset_nfc(struct ctrr_pio *p)
{
	p->nfc_reset = true;
	if (!afford(p, 2))
		return out_of_budget(p);
	wr(p, CTRR_NFC_ECC_CTL, 0);
	wr(p, CTRR_NFC_CTL, CTRR_NFC_RESET);
	if (poll(p, CTRR_NFC_CTL, CTRR_NFC_RESET, 0, CTRR_PIO_RESET_US))
		return fail(p, "controller reset", -ETIMEDOUT);
	if (!afford(p, 3))
		return out_of_budget(p);
	wr(p, CTRR_NFC_TIMING_CTL, p->cfg.timing_ctl);
	wr(p, CTRR_NFC_TIMING_CFG, p->cfg.timing_cfg);
	if (rd(p, CTRR_NFC_ST) & CTRR_NFC_BUSY)
		return fail(p, "controller busy after reset", -EBUSY);
	return 0;
}

/*
 * Bring the controller into the state sunxi_nand keeps between operations,
 * without waiting longer than the budget allows:
 *  1. NFC interrupts off, so that no flag is cleared behind our back.
 *  2. Let a command or a DMA page transfer that a stopped CPU started run
 *     to its end (CTRR_PIO_IDLE_US). If the controller stays busy (e.g. a
 *     DMA page operation whose DMA channel never started), reset it
 *     (ctrr_pio_reset_nfc()).
 *  3. ECC, randomizer and DMA off (sunxi_nfc_hw_ecc_disable(),
 *     sunxi_nfc_randomizer_disable(), sunxi_nfc_dma_op_cleanup(); sunxi
 *     :695, :649, :406), the chip selected (sunxi_nfc_select_chip()),
 *     stale flags cleared.
 *  4. Let the chip end a program or erase before FFh could abort it
 *     (CTRR_PIO_READY_US). A chip still busy after that is reset anyway:
 *     an aborted erase is recoverable, a boot ROM that cannot read boot0
 *     is not.
 */
static int ctrr_pio_prepare(struct ctrr_pio *p)
{
	const u32 rb = CTRR_NFC_RB_STATE(p->cfg.rb);
	int ret;

	if (!afford(p, 2))
		return out_of_budget(p);
	wr(p, CTRR_NFC_INT, 0);
	if (rd(p, CTRR_NFC_ST) & CTRR_NFC_BUSY) {
		p->nfc_busy = true;
		if (poll(p, CTRR_NFC_ST, CTRR_NFC_BUSY, 0, CTRR_PIO_IDLE_US)) {
			ret = ctrr_pio_reset_nfc(p);
			if (ret)
				return ret;
		}
	}

	if (!afford(p, 5))
		return out_of_budget(p);
	wr(p, CTRR_NFC_ECC_CTL, rd(p, CTRR_NFC_ECC_CTL) &
	   ~(CTRR_NFC_ECC_EN | CTRR_NFC_RANDOM_EN));
	wr(p, CTRR_NFC_CTL, p->cfg.ctl & ~CTRR_NFC_RAM_METHOD);
	wr(p, CTRR_NFC_ST, CTRR_NFC_INT_MASK);

	if (!(rd(p, CTRR_NFC_ST) & rb)) {
		p->chip_busy = true;
		if (poll(p, CTRR_NFC_ST, rb, rb, CTRR_PIO_READY_US))
			p->chip_stuck = true;
	}
	if (!p->left_us)
		return out_of_budget(p);
	return 0;
}

/*
 * hynix_rr_io.exec for the polled path: one operation, the register
 * sequence of sunxi_nfc_exec_subop() (sunxi :1828-1857) with every wait
 * bounded by the budget. A timed-out command is not cleaned up: the caller
 * stops at the first error.
 */
static int ctrr_pio_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct ctrr_pio *p = ctx;
	struct ctrr_nfc_cmd c;
	bool wait_rb, data_in;
	unsigned int i;
	int ret;

	ret = ctrr_pio_encode(op, &c);
	if (ret)
		return fail(p, "operation not supported", ret);
	wait_rb = c.cmd & CTRR_NFC_WAIT_FLAG;
	data_in = (c.cmd & CTRR_NFC_DATA_TRANS) &&
		  !(c.cmd & CTRR_NFC_ACCESS_DIR);

	/* sunxi_nfc_wait_cmd_fifo_empty(), sunxi :318-330 */
	if (poll(p, CTRR_NFC_ST, CTRR_NFC_CMD_FIFO_STATUS, 0, CTRR_PIO_OP_US))
		return fail(p, "command FIFO", -ETIMEDOUT);
	if (!afford(p, 7))	/* the most one command writes */
		return out_of_budget(p);
	wr(p, CTRR_NFC_ST, CTRR_NFC_CMD_INT_FLAG);
	if (c.cmd & CTRR_NFC_SEND_ADR) {
		wr(p, CTRR_NFC_ADDR_LOW, c.addr[0]);
		wr(p, CTRR_NFC_ADDR_HIGH, c.addr[1]);
	}
	if (c.cmd & CTRR_NFC_SEND_CMD2)
		wr(p, CTRR_NFC_RCMD_SET, c.rcmd);
	if (c.cmd & CTRR_NFC_DATA_TRANS) {
		wr(p, CTRR_NFC_CNT, c.cnt);
		if (c.cmd & CTRR_NFC_ACCESS_DIR) {
			charge(p, 1);
			p->ops->wr8(p->ctx, CTRR_NFC_RAM0, c.data);
		}
	}
	wr(p, CTRR_NFC_CMD, c.cmd);

	/* sunxi_nfc_wait_events(nfc, NFC_CMD_INT_FLAG, ...), sunxi :278-316 */
	if (poll(p, CTRR_NFC_ST, CTRR_NFC_CMD_INT_FLAG, CTRR_NFC_CMD_INT_FLAG,
		 wait_rb ? CTRR_PIO_WAIT_OP_US : CTRR_PIO_OP_US))
		return fail(p, wait_rb ? "wait for R/B" : "command completion",
			    -ETIMEDOUT);
	if (!afford(p, 1 + CTRR_PIO_MAX_DIN))
		return out_of_budget(p);
	wr(p, CTRR_NFC_ST, CTRR_NFC_CMD_INT_FLAG);
	if (data_in && buf) {
		for (i = 0; i < c.cnt; i++) {
			charge(p, 1);
			buf[i] = p->ops->rd8(p->ctx, CTRR_NFC_RAM0 + i);
		}
	}
	return 0;
}

/* --- emergency restore ------------------------------------------------------ */

/*
 * Every operation except the reset and the 37h read-back can change a
 * register or a mode of the chip (36h frames, 16h, the OTP entry). The glue
 * marks the level unknown before it sends one (SPEC §5.3).
 */
bool ctrr_op_may_change_regs(const struct hynix_rr_op *op)
{
	return op->type != HYNIX_RR_OP_RESET &&
	       op->type != HYNIX_RR_OP_CMD_ADDR_DIN;
}

/*
 * The page read before the 37h read-back. On the bench, 37h right after a
 * register write returned the values of the last read (BENCH-TEST.md
 * section 7). This is the 2-byte read of row 0x200 (SPEC §3.1 step 9),
 * outside OTP mode a plain array read, which also makes the chip use
 * level 0 before the reset.
 */
static const struct hynix_rr_op ctrr_settle_read = {
	.type = HYNIX_RR_OP_READ_PAGE, .page = HYNIX_RR_OTP_PAGE,
	.len = HYNIX_RR_HDR_BYTES,
};

/*
 * SPEC §5.3: if @level (the level the glue tracked) is not 0, bring the
 * controller into a known state and write level 0 like any restore (FFh,
 * then the eight registers), read one page, then read the registers back
 * with 37h.
 * Returns 0 when level 0 was written or nothing had to be done, else the
 * first error; @rep says what happened.
 */
int ctrr_emergency_restore(struct ctrr_pio *p, const struct hynix_rr_table *t,
			   int level, struct ctrr_emerg_report *rep)
{
	struct hynix_rr_io io = { .exec = ctrr_pio_exec, .ctx = p };
	u8 settle[HYNIX_RR_HDR_BYTES];
	int ret;

	memset(rep, 0, sizeof(*rep));
	rep->level = level;
	rep->readback_ret = -EAGAIN;	/* not attempted */
	if (level == 0)
		return 0;

	ret = ctrr_pio_prepare(p);
	if (!ret)
		ret = hynix_rr_restore_defaults(&io, t);
	if (!ret) {
		rep->readback_ret = hynix_rr_exec(&io, &ctrr_settle_read, settle);
		if (!rep->readback_ret)
			rep->readback_ret = hynix_rr_read_regs(&io, rep->regs);
		rep->readback_ok = !rep->readback_ret &&
				   !memcmp(rep->regs, t->val[0], HYNIX_RR_REGS);
	}
	rep->ret = ret;
	rep->failed = p->failed;
	rep->spent_us = p->budget_us - p->left_us;
	rep->nfc_busy = p->nfc_busy;
	rep->nfc_reset = p->nfc_reset;
	rep->chip_busy = p->chip_busy;
	rep->chip_stuck = p->chip_stuck;
	return ret;
}
