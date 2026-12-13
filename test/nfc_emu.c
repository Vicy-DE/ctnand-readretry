// SPDX-License-Identifier: GPL-2.0-or-later
/* TEST ONLY: register model of the A10/A20 NAND controller, see nfc_emu.h */
#include <stdio.h>
#include <string.h>

#include "nfc_emu.h"
#include "sunxi_nfc_model.h"

#define BUSY	(CTRR_NFC_CMD_FIFO_STATUS | CTRR_NFC_STA)

static void violation(struct nfc_emu *e, const char *what)
{
	e->violations++;
	snprintf(e->last_violation, sizeof(e->last_violation), "%s (t=%llu us)",
		 what, e->now);
}

/* advance the clock and let pending events happen */
static void tick(struct nfc_emu *e, unsigned int us)
{
	e->now += us;
	if (e->resetting && !e->reset_stuck && e->now >= e->reset_done_at) {
		e->resetting = false;
		e->resets++;
		/* what the driver must write again after sunxi_nfc_rst() */
		e->ctl = 0;
		e->timing_ctl = 0;
		e->timing_cfg = 0;
		e->ecc_ctl = 0;
		e->inten = 0;
		e->st = 0;
		e->stuck = false;
		e->busy_until = 0;
		e->cmd_running = false;
	}
	if (e->cmd_running && !e->no_int && e->now >= e->cmd_done_at) {
		e->cmd_running = false;
		e->st |= CTRR_NFC_CMD_INT_FLAG;
	}
}

static bool chip_ready(const struct nfc_emu *e)
{
	return !e->rb_stuck && e->now >= e->chip_ready_at;
}

static bool nfc_busy(const struct nfc_emu *e)
{
	return e->stuck || e->resetting || e->now < e->busy_until ||
	       e->cmd_running;
}

static void run_cmd(struct nfc_emu *e, u32 cmd)
{
	u32 addrs[2] = { e->addr_low, e->addr_high };
	unsigned long long done;
	u8 buf[CTRR_PIO_MAX_DIN] = { 0 };
	u32 n = (cmd & CTRR_NFC_DATA_TRANS) ? e->cnt : 0;

	if (nfc_busy(e))
		violation(e, "command written while the controller is busy");
	if ((e->ctl & ~CTRR_NFC_RAM_METHOD) != e->want_ctl)
		violation(e, "command without the chip selected (CTL)");
	if (e->ctl & CTRR_NFC_RAM_METHOD)
		violation(e, "command in DMA mode");
	if (e->ecc_ctl & (CTRR_NFC_ECC_EN | CTRR_NFC_RANDOM_EN))
		violation(e, "command with ECC or randomizer on");
	if (e->timing_ctl != e->want_timing_ctl ||
	    e->timing_cfg != e->want_timing_cfg)
		violation(e, "command with other timings than the driver's");
	if (e->inten)
		violation(e, "command with NFC interrupts on");
	if ((cmd & 0xc0000000u) || !(cmd & CTRR_NFC_SEND_CMD1))
		violation(e, "not a plain command");
	if ((cmd & CTRR_NFC_DATA_TRANS) &&
	    (!e->cnt || e->cnt > ((cmd & CTRR_NFC_ACCESS_DIR) ? 1u : CTRR_PIO_MAX_DIN)))
		violation(e, "data transfer of an unexpected length");
	if ((cmd & CTRR_NFC_SEND_CMD2) && e->rcmd != HYNIX_RR_CMD_READSTART)
		violation(e, "second command is not 30h");

	e->cmds++;
	if ((cmd & 0xff) == HYNIX_RR_CMD_RESET && !chip_ready(e)) {
		/* FFh aborts the program or erase the chip is busy with */
		e->resets_while_chip_busy++;
		if (!e->rb_stuck)
			e->chip_ready_at = e->now + e->abort_us;
	}
	if (n > CTRR_PIO_MAX_DIN)
		n = CTRR_PIO_MAX_DIN;
	snfc_run(e->chip, cmd, e->rcmd, addrs, n, e->ram0, buf);
	if ((cmd & CTRR_NFC_DATA_TRANS) && !(cmd & CTRR_NFC_ACCESS_DIR))
		memcpy(e->ram0, buf, n);

	done = e->now + e->cmd_us;
	if (cmd & CTRR_NFC_WAIT_FLAG) {
		if (e->rb_stuck)
			done = ~0ull;
		else if (e->chip_ready_at > done)
			done = e->chip_ready_at;
	}
	e->cmd_running = true;
	e->cmd_done_at = done;
}

static u32 emu_readl(void *ctx, unsigned int off)
{
	struct nfc_emu *e = ctx;
	u32 v = 0;

	e->accesses++;
	tick(e, 1);
	switch (off) {
	case CTRR_NFC_CTL:
		v = e->resetting ? (e->ctl | CTRR_NFC_RESET) : e->ctl;
		break;
	case CTRR_NFC_ST:
		v = e->st;
		if (e->stuck || e->resetting || e->now < e->busy_until)
			v |= BUSY;
		else if (e->cmd_running)
			v |= CTRR_NFC_STA;
		if (chip_ready(e))
			v |= CTRR_NFC_RB_STATE(e->rb);
		break;
	case CTRR_NFC_INT:
		v = e->inten;
		break;
	case CTRR_NFC_TIMING_CTL:
		v = e->timing_ctl;
		break;
	case CTRR_NFC_TIMING_CFG:
		v = e->timing_cfg;
		break;
	case CTRR_NFC_ECC_CTL:
		v = e->ecc_ctl;
		break;
	default:
		violation(e, "read of an unexpected register");
	}
	return v;
}

static void emu_writel(void *ctx, unsigned int off, u32 val)
{
	struct nfc_emu *e = ctx;

	e->accesses++;
	tick(e, 1);
	if (e->resetting && off != CTRR_NFC_ST)
		violation(e, "register written during a controller reset");
	switch (off) {
	case CTRR_NFC_CTL:
		if (val & CTRR_NFC_RESET) {
			e->resetting = true;
			e->reset_done_at = e->now + e->reset_us;
			e->ctl = 0;
		} else {
			e->ctl = val;
		}
		break;
	case CTRR_NFC_ST:
		e->st &= ~(val & CTRR_NFC_INT_MASK);
		break;
	case CTRR_NFC_INT:
		e->inten = val;
		break;
	case CTRR_NFC_TIMING_CTL:
		e->timing_ctl = val;
		break;
	case CTRR_NFC_TIMING_CFG:
		e->timing_cfg = val;
		break;
	case CTRR_NFC_ADDR_LOW:
		e->addr_low = val;
		break;
	case CTRR_NFC_ADDR_HIGH:
		e->addr_high = val;
		break;
	case CTRR_NFC_RCMD_SET:
		e->rcmd = val;
		break;
	case CTRR_NFC_CNT:
		e->cnt = val;
		break;
	case CTRR_NFC_ECC_CTL:
		e->ecc_ctl = val;
		break;
	case CTRR_NFC_CMD:
		run_cmd(e, val);
		break;
	default:
		violation(e, "write to an unexpected register");
	}
}

static u8 emu_readb(void *ctx, unsigned int off)
{
	struct nfc_emu *e = ctx;

	e->accesses++;
	tick(e, 1);
	if (off < CTRR_NFC_RAM0 || off >= CTRR_NFC_RAM0 + CTRR_PIO_MAX_DIN) {
		violation(e, "byte read outside RAM0");
		return 0;
	}
	if (e->cmd_running)
		violation(e, "RAM0 read before the command completed");
	return e->ram0[off - CTRR_NFC_RAM0];
}

static void emu_writeb(void *ctx, unsigned int off, u8 val)
{
	struct nfc_emu *e = ctx;

	e->accesses++;
	tick(e, 1);
	if (off != CTRR_NFC_RAM0)
		violation(e, "byte write outside RAM0");
	if (nfc_busy(e))
		violation(e, "RAM0 written while the controller is busy");
	e->ram0[0] = val;
}

static void emu_udelay(void *ctx, unsigned int us)
{
	tick(ctx, us);
}

const struct ctrr_pio_ops nfc_emu_ops = {
	.rd32 = emu_readl,
	.wr32 = emu_writel,
	.rd8 = emu_readb,
	.wr8 = emu_writeb,
	.delay_us = emu_udelay,
};

void nfc_emu_init(struct nfc_emu *e, struct hm_chip *chip, unsigned int cs,
		  unsigned int rb, struct ctrr_pio_cfg *cfg)
{
	memset(e, 0, sizeof(*e));
	e->chip = chip;
	e->rb = rb;
	/* sunxi_nfc_select_chip(): EN, CE, R/B, page shift 13 - 10 */
	e->want_ctl = CTRR_NFC_EN | CTRR_NFC_CE_SEL(cs) | CTRR_NFC_RB_SEL(rb) |
		      (3u << 8);
	e->want_timing_ctl = 0x100;
	e->want_timing_cfg = 0x7f5;
	e->ctl = e->want_ctl;
	e->timing_ctl = e->want_timing_ctl;
	e->timing_cfg = e->want_timing_cfg;
	e->reset_us = 2;
	e->cmd_us = 1;
	e->abort_us = 500;
	if (cfg) {
		cfg->ctl = e->ctl;
		cfg->timing_ctl = e->timing_ctl;
		cfg->timing_cfg = e->timing_cfg;
		cfg->rb = rb;
	}
}

void nfc_emu_mid_page_op(struct nfc_emu *e)
{
	e->ctl |= CTRR_NFC_RAM_METHOD;
	e->ecc_ctl |= CTRR_NFC_ECC_EN | CTRR_NFC_RANDOM_EN | (8u << 12);
	e->inten = CTRR_NFC_CMD_INT_FLAG;	/* CMD_INT_ENABLE has the same bit */
	e->st |= CTRR_NFC_CMD_INT_FLAG;		/* a stale completion */
}
