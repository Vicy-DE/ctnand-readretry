/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ctrr_pio: the emergency restore of ctnand_rr (SPEC §5.3).
 *
 * The read-retry registers survive every warm reset; only a power cycle
 * clears them. If the system restarts while the chip is at a retry level,
 * the boot ROM cannot read boot0. Restart handlers and panic notifiers run
 * with interrupts off, other CPUs stopped, possibly with chip->lock held by
 * a stopped CPU and the controller in the middle of a command: no locks, no
 * sleeping, no driver calls. This file drives the Allwinner A10/A20 NAND
 * controller (NFC) directly, by polling its registers, every wait bounded by
 * one time budget, and sends level 0 through hynix_rr_restore_defaults(), the
 * same sequence and allow-list as the normal path.
 *
 * Portable like hynix_rr.c: register access and delays come from the
 * caller, so the userspace tests run it on a register model of the
 * controller (test/nfc_emu.c).
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#ifndef CTRR_PIO_H
#define CTRR_PIO_H

#include "hynix_rr.h"

/*
 * NFC registers and bits used here: the same offsets and values as
 * Linux drivers/mtd/nand/raw/sunxi_nand.c (6.12, 6.18), names with
 * CTRR_ instead of NFC_REG_ / NFC_.
 */
#define CTRR_NFC_CTL		0x0000
#define CTRR_NFC_ST		0x0004
#define CTRR_NFC_INT		0x0008
#define CTRR_NFC_TIMING_CTL	0x000c
#define CTRR_NFC_TIMING_CFG	0x0010
#define CTRR_NFC_ADDR_LOW	0x0014
#define CTRR_NFC_ADDR_HIGH	0x0018
#define CTRR_NFC_CNT		0x0020
#define CTRR_NFC_CMD		0x0024
#define CTRR_NFC_RCMD_SET	0x0028	/* second command of a read (30h) */
#define CTRR_NFC_ECC_CTL	0x0034
#define CTRR_NFC_RAM0		0x0400
#define CTRR_NFC_MAP_SIZE	0x0800	/* registers + RAM0, what must be mapped */

/* CTL */
#define CTRR_NFC_EN		(1u << 0)
#define CTRR_NFC_RESET		(1u << 1)
#define CTRR_NFC_RB_SEL_MSK	(1u << 3)
#define CTRR_NFC_RB_SEL(x)	((u32)(x) << 3)
#define CTRR_NFC_RAM_METHOD	(1u << 14)	/* data through DMA */
#define CTRR_NFC_CE_SEL_MSK	(7u << 24)
#define CTRR_NFC_CE_SEL(x)	((u32)(x) << 24)
/* ST; the flags of CTRR_NFC_INT_MASK are cleared by writing 1 */
#define CTRR_NFC_CMD_INT_FLAG	(1u << 1)
#define CTRR_NFC_CMD_FIFO_STATUS (1u << 3)	/* command FIFO full */
#define CTRR_NFC_STA		(1u << 4)	/* controller busy */
#define CTRR_NFC_INT_MASK	(7u << 0)	/* B2R, CMD, DMA */
#define CTRR_NFC_RB_STATE(x)	(1u << ((x) + 8))	/* R/B pin x high: ready */
/* CMD */
#define CTRR_NFC_ADR_NUM(x)	(((u32)(x) - 1u) << 16)
#define CTRR_NFC_SEND_ADR	(1u << 19)
#define CTRR_NFC_ACCESS_DIR	(1u << 20)	/* data host -> chip */
#define CTRR_NFC_DATA_TRANS	(1u << 21)
#define CTRR_NFC_SEND_CMD1	(1u << 22)
#define CTRR_NFC_WAIT_FLAG	(1u << 23)	/* wait for R/B before done */
#define CTRR_NFC_SEND_CMD2	(1u << 24)
#define CTRR_NFC_DATA_SWAP_METHOD (1u << 26)
/* ECC_CTL */
#define CTRR_NFC_ECC_EN		(1u << 0)
#define CTRR_NFC_RANDOM_EN	(1u << 9)

/*
 * Time limits in microseconds. Every register access is charged 1 us and
 * every poll step 1 us of delay, all from one budget, so the whole restore
 * takes at most CTRR_PIO_BUDGET_US as long as a register access takes less
 * than 1 us (an AHB access on the A20 takes well under that).
 */
#define CTRR_PIO_BUDGET_US	50000	/* the whole emergency restore */
#define CTRR_PIO_IDLE_US	20000	/* controller ends a command or DMA page */
#define CTRR_PIO_RESET_US	1000	/* controller reset bit clears */
#define CTRR_PIO_READY_US	15000	/* chip ends a program or erase */
#define CTRR_PIO_WAIT_OP_US	5000	/* operation that waits for R/B (FFh, 38h, read) */
#define CTRR_PIO_OP_US		1000	/* any other operation */

/* Register access, supplied by the caller */
struct ctrr_pio_ops {
	u32 (*rd32)(void *ctx, unsigned int off);
	void (*wr32)(void *ctx, unsigned int off, u32 val);
	u8 (*rd8)(void *ctx, unsigned int off);
	void (*wr8)(void *ctx, unsigned int off, u8 val);
	void (*delay_us)(void *ctx, unsigned int us);	/* busy wait */
};

/* The controller set-up for the chip, as sunxi_nand left it (read at bind) */
struct ctrr_pio_cfg {
	u32 ctl;		/* CTL: EN, chip select, R/B select, page shift */
	u32 timing_ctl;
	u32 timing_cfg;
	unsigned int rb;	/* R/B pin of the chip (the polled path needs one) */
};

struct ctrr_pio {
	const struct ctrr_pio_ops *ops;
	void *ctx;
	struct ctrr_pio_cfg cfg;
	unsigned int budget_us;
	unsigned int left_us;	/* budget left */
	/* what was found, for the report */
	bool nfc_busy;		/* controller busy when the restore started */
	bool nfc_reset;		/* ... and still busy after CTRR_PIO_IDLE_US: reset */
	bool chip_busy;		/* R/B low when the restore started */
	bool chip_stuck;	/* ... and still low after CTRR_PIO_READY_US */
	const char *failed;	/* the step that failed, NULL if none */
};

/* One operation as the controller takes it (ctrr_pio_encode()) */
#define CTRR_PIO_MAX_DIN	2	/* data bytes in: 37h 1, the page read 2 */

struct ctrr_nfc_cmd {
	u32 cmd;		/* NFC_REG_CMD */
	u32 addr[2];		/* NFC_REG_ADDR_LOW, NFC_REG_ADDR_HIGH */
	u32 rcmd;		/* NFC_REG_RCMD_SET, with CTRR_NFC_SEND_CMD2 */
	u32 cnt;		/* data bytes, with CTRR_NFC_DATA_TRANS */
	u8 data;		/* the byte out (36h frames) */
};

int ctrr_pio_check_cfg(const struct ctrr_pio_cfg *cfg, unsigned int cs);
void ctrr_pio_init(struct ctrr_pio *p, const struct ctrr_pio_ops *ops,
		   void *ctx, const struct ctrr_pio_cfg *cfg,
		   unsigned int budget_us);
unsigned int ctrr_pio_spent_us(const struct ctrr_pio *p);
int ctrr_pio_encode(const struct hynix_rr_op *op, struct ctrr_nfc_cmd *c);
int ctrr_pio_prepare(struct ctrr_pio *p);
int ctrr_pio_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf);

/* --- level tracking for the emergency path -------------------------------- */

/* Can @op change the chip's registers or modes? (FFh and 37h cannot.) */
bool ctrr_op_may_change_regs(const struct hynix_rr_op *op);

/* What one emergency restore did */
struct ctrr_emerg_report {
	int level;			/* tracked level before, or HYNIX_RR_LEVEL_UNKNOWN */
	int ret;			/* 0: level 0 written (or nothing to do) */
	const char *failed;		/* step that failed */
	int readback_ret;		/* page read + 37h read-back: 0 = regs[] valid */
	bool readback_ok;		/* regs[] equal level 0 of the table */
	u8 regs[HYNIX_RR_REGS];
	unsigned int spent_us;
	bool nfc_busy, nfc_reset, chip_busy, chip_stuck;
};

int ctrr_emergency_restore(struct ctrr_pio *p, const struct hynix_rr_table *t,
			   int level, struct ctrr_emerg_report *rep);

#endif /* CTRR_PIO_H */
