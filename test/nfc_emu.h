/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * TEST ONLY: register-level model of the A10/A20 NAND controller for the
 * emergency restore (ctrr_pio.c), with simulated time and faults.
 *
 * Registers: CTL (reset bit clears after reset_us), ST (CMD_INT_FLAG set
 * when a command completes; FIFO/STA busy; R/B pin state; flags cleared by
 * writing 1), INT, TIMING_CTL/CFG, ADDR_LOW/HIGH, RCMD_SET, CNT, ECC_CTL,
 * CMD and the first bytes of RAM0. A CMD write runs the command word
 * through snfc_run() into the Hynix bus model, as simsunxi does in the
 * QEMU test.
 *
 * Time: every register access takes 1 us, udelay(n) n us; the busy windows
 * below are measured on this clock. Every access the code makes is checked
 * against what sunxi_nand guarantees around a command; each breach counts
 * as a violation.
 */
#ifndef NFC_EMU_H
#define NFC_EMU_H

#include "ctrr_pio.h"
#include "hynix_model.h"

struct nfc_emu {
	struct hm_chip *chip;		/* the bus model behind the controller */

	/* registers */
	u32 ctl, st, inten, timing_ctl, timing_cfg, addr_low, addr_high;
	u32 rcmd, cnt, ecc_ctl;
	u8 ram0[CTRR_PIO_MAX_DIN];

	/* what the controller must hold when a command is written */
	u32 want_ctl;			/* EN, CE, R/B select as the driver set them */
	u32 want_timing_ctl, want_timing_cfg;
	unsigned int rb;		/* R/B pin of the chip */

	/* simulated time, microseconds */
	unsigned long long now;
	unsigned long long busy_until;	/* controller busy (FIFO full, STA) */
	unsigned long long cmd_done_at;	/* running command completes */
	unsigned long long chip_ready_at;	/* chip R/B goes high */
	unsigned long long reset_done_at;
	bool cmd_running;
	bool resetting;

	/* faults */
	bool stuck;			/* busy until a controller reset */
	bool reset_stuck;		/* the reset bit never clears */
	unsigned int reset_us;		/* reset bit clears after this (default 2) */
	bool rb_stuck;			/* R/B low for ever */
	bool no_int;			/* commands never complete */
	unsigned int cmd_us;		/* a command takes this long (default 1) */
	unsigned int abort_us;		/* FFh while the chip is busy: R/B low this long */

	/* observations */
	unsigned int accesses;
	unsigned int cmds;
	unsigned int resets;
	unsigned int resets_while_chip_busy;	/* FFh sent while R/B was low */
	unsigned int violations;
	char last_violation[96];
};

extern const struct ctrr_pio_ops nfc_emu_ops;

/*
 * A controller as sunxi_nand leaves it between operations, chip select
 * @cs, R/B pin @rb, at time 0, idle. @cfg receives what the module reads at
 * bind.
 */
void nfc_emu_init(struct nfc_emu *e, struct hm_chip *chip, unsigned int cs,
		  unsigned int rb, struct ctrr_pio_cfg *cfg);
/* the state a stopped DMA page read leaves: DMA, ECC, randomizer on, IRQ on */
void nfc_emu_mid_page_op(struct nfc_emu *e);

#endif
