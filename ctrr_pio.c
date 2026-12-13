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

#define CTRR_NFC_BUSY	(CTRR_NFC_CMD_FIFO_STATUS | CTRR_NFC_STA)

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

unsigned int ctrr_pio_spent_us(const struct ctrr_pio *p)
{
	return p->budget_us - p->left_us;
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

static int fail(struct ctrr_pio *p, const char *step, int err)
{
	if (!p->failed)
		p->failed = step;
	return err;
}

/* --- operations ------------------------------------------------------------- */

/*
 * One hynix_rr operation as one NFC command word, exactly as
 * sunxi_nfc_exec_subop() (sunxi :1764-1858) encodes the nand_operation that
 * ctnand_rr_main.c builds for it (SPEC §9.1): the command in CMD1, one
 * address cycle, one data byte through RAM0, R/B wait for FFh and 38h.
 * Only the operations of a restore, the OTP exit and the 37h read-back are
 * needed here; the OTP read is never sent this way.
 */
int ctrr_pio_encode(const struct hynix_rr_op *op, u32 *cmd, u32 *addr,
		    u8 *data)
{
	const u32 addr1 = CTRR_NFC_SEND_ADR | CTRR_NFC_ADR_NUM(1);
	const u32 data1 = CTRR_NFC_DATA_TRANS | CTRR_NFC_DATA_SWAP_METHOD;

	*addr = 0;
	*data = 0;
	switch (op->type) {
	case HYNIX_RR_OP_RESET:
		*cmd = CTRR_NFC_SEND_CMD1 | HYNIX_RR_CMD_RESET | CTRR_NFC_WAIT_FLAG;
		return 0;
	case HYNIX_RR_OP_CMD:
		*cmd = CTRR_NFC_SEND_CMD1 | op->cmd;
		return 0;
	case HYNIX_RR_OP_CMD_WAIT:
		*cmd = CTRR_NFC_SEND_CMD1 | op->cmd | CTRR_NFC_WAIT_FLAG;
		return 0;
	case HYNIX_RR_OP_CMD_ADDR_DOUT:
		*cmd = CTRR_NFC_SEND_CMD1 | op->cmd | addr1 | data1 |
		       CTRR_NFC_ACCESS_DIR;
		*addr = op->addr;
		*data = op->data;
		return 0;
	case HYNIX_RR_OP_CMD_ADDR_DIN:
		if (op->len != 1)
			return -EINVAL;
		*cmd = CTRR_NFC_SEND_CMD1 | op->cmd | addr1 | data1;
		*addr = op->addr;
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/*
 * Bring the controller into the state sunxi_nand keeps between operations,
 * without waiting longer than the budget allows:
 *  1. NFC interrupts off, so that no flag is cleared behind our back.
 *  2. Let a command or a DMA page transfer that a stopped CPU started run
 *     to its end (CTRR_PIO_IDLE_US). If the controller stays busy (e.g. a
 *     DMA page operation whose DMA channel never started), reset it like
 *     sunxi_nfc_rst() (sunxi :332-347) and write the chip's timings back.
 *  3. ECC, randomizer and DMA off (sunxi_nfc_hw_ecc_disable(),
 *     sunxi_nfc_randomizer_disable(), sunxi_nfc_dma_op_cleanup(); sunxi
 *     :695, :649, :406), the chip selected (sunxi_nfc_select_chip()),
 *     stale flags cleared.
 *  4. Let the chip end a program or erase before FFh could abort it
 *     (CTRR_PIO_READY_US). A chip still busy after that is reset anyway:
 *     an aborted erase is recoverable, a boot ROM that cannot read boot0
 *     is not.
 */
int ctrr_pio_prepare(struct ctrr_pio *p)
{
	const u32 rb = CTRR_NFC_RB_STATE(p->cfg.rb);
	const char *budget = "time budget";

	if (!afford(p, 2))
		return fail(p, budget, -ETIMEDOUT);
	wr(p, CTRR_NFC_INT, 0);
	if (rd(p, CTRR_NFC_ST) & CTRR_NFC_BUSY) {
		p->nfc_busy = true;
		if (poll(p, CTRR_NFC_ST, CTRR_NFC_BUSY, 0, CTRR_PIO_IDLE_US)) {
			p->nfc_reset = true;
			if (!afford(p, 2))
				return fail(p, budget, -ETIMEDOUT);
			wr(p, CTRR_NFC_ECC_CTL, 0);
			wr(p, CTRR_NFC_CTL, CTRR_NFC_RESET);
			if (poll(p, CTRR_NFC_CTL, CTRR_NFC_RESET, 0,
				 CTRR_PIO_RESET_US))
				return fail(p, "controller reset", -ETIMEDOUT);
			if (!afford(p, 3))
				return fail(p, budget, -ETIMEDOUT);
			wr(p, CTRR_NFC_TIMING_CTL, p->cfg.timing_ctl);
			wr(p, CTRR_NFC_TIMING_CFG, p->cfg.timing_cfg);
			if (rd(p, CTRR_NFC_ST) & CTRR_NFC_BUSY)
				return fail(p, "controller busy after reset",
					    -EBUSY);
		}
	}
	if (!afford(p, 5))
		return fail(p, budget, -ETIMEDOUT);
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
		return fail(p, budget, -ETIMEDOUT);
	return 0;
}

/*
 * hynix_rr_io.exec for the polled path: one operation, the register
 * sequence of sunxi_nfc_exec_subop() (sunxi :1828-1857) with every wait
 * bounded by the budget. A timed-out command is not cleaned up: the caller
 * stops at the first error.
 */
int ctrr_pio_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct ctrr_pio *p = ctx;
	u32 cmd, addr;
	u8 data;
	int ret;

	ret = ctrr_pio_encode(op, &cmd, &addr, &data);
	if (ret)
		return fail(p, "operation not supported", ret);

	/* sunxi_nfc_wait_cmd_fifo_empty(), sunxi :318-330 */
	if (poll(p, CTRR_NFC_ST, CTRR_NFC_CMD_FIFO_STATUS, 0, CTRR_PIO_OP_US))
		return fail(p, "command FIFO", -ETIMEDOUT);
	if (!afford(p, 6))
		return fail(p, "time budget", -ETIMEDOUT);
	wr(p, CTRR_NFC_ST, CTRR_NFC_CMD_INT_FLAG);
	if (cmd & CTRR_NFC_SEND_ADR) {
		wr(p, CTRR_NFC_ADDR_LOW, addr);
		wr(p, CTRR_NFC_ADDR_HIGH, 0);
	}
	if (cmd & CTRR_NFC_DATA_TRANS) {
		wr(p, CTRR_NFC_CNT, 1);
		if (cmd & CTRR_NFC_ACCESS_DIR) {
			charge(p, 1);
			p->ops->wr8(p->ctx, CTRR_NFC_RAM0, data);
		}
	}
	wr(p, CTRR_NFC_CMD, cmd);

	/* sunxi_nfc_wait_events(nfc, NFC_CMD_INT_FLAG, ...), sunxi :278-316 */
	if (poll(p, CTRR_NFC_ST, CTRR_NFC_CMD_INT_FLAG, CTRR_NFC_CMD_INT_FLAG,
		 cmd & CTRR_NFC_WAIT_FLAG ? CTRR_PIO_WAIT_OP_US : CTRR_PIO_OP_US))
		return fail(p, cmd & CTRR_NFC_WAIT_FLAG ? "wait for R/B" :
			    "command completion", -ETIMEDOUT);
	if (!afford(p, 2))
		return fail(p, "time budget", -ETIMEDOUT);
	wr(p, CTRR_NFC_ST, CTRR_NFC_CMD_INT_FLAG);
	if ((cmd & CTRR_NFC_DATA_TRANS) && !(cmd & CTRR_NFC_ACCESS_DIR) && buf) {
		charge(p, 1);
		*buf = p->ops->rd8(p->ctx, CTRR_NFC_RAM0);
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
 * SPEC §5.3: if @level (the level the glue tracked) is not 0, bring the
 * controller into a known state and write level 0 like any restore (FFh,
 * then the eight registers), then read the registers back with 37h.
 * Returns 0 when level 0 was written or nothing had to be done, else the
 * first error; @rep says what happened.
 */
int ctrr_emergency_restore(struct ctrr_pio *p, const struct hynix_rr_table *t,
			   int level, struct ctrr_emerg_report *rep)
{
	struct hynix_rr_io io = { .exec = ctrr_pio_exec, .ctx = p };
	int ret = 0;

	memset(rep, 0, sizeof(*rep));
	rep->level = level;
	rep->readback_ret = -EAGAIN;	/* not attempted */
	if (level == 0)
		return 0;

	ret = ctrr_pio_prepare(p);
	if (!ret)
		ret = hynix_rr_restore_defaults(&io, t);
	if (!ret) {
		rep->readback_ret = hynix_rr_read_regs(&io, rep->regs);
		rep->readback_ok = !rep->readback_ret &&
				   !memcmp(rep->regs, t->val[0], HYNIX_RR_REGS);
	}
	rep->ret = ret;
	rep->failed = p->failed;
	rep->spent_us = ctrr_pio_spent_us(p);
	rep->nfc_busy = p->nfc_busy;
	rep->nfc_reset = p->nfc_reset;
	rep->chip_busy = p->chip_busy;
	rep->chip_stuck = p->chip_stuck;
	return ret;
}
