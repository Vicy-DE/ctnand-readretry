// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * ctnand_rr: read-retry for the SK Hynix H27UCG8T2ATR-BC behind sunxi_nand,
 * installed after probe into an unmodified kernel (Debian 6.12 armmp,
 * Armbian 6.18).
 *
 * The NAND core already has the retry loop (nand_do_read_ops(): on an
 * uncorrectable page it calls chip->ops.setup_read_retry() with modes
 * 1 .. read_retries - 1 and finally 0). This module reads the chip's OTP
 * table, validates it and fills in that hook. Everything chip-specific is
 * in hynix_rr.c; SPEC.md is the specification.
 *
 * Kernel interface: struct fields and inline helpers of rawnand.h / mtd.h,
 * and the exported nand_reset_op(), nand_read_page_op(),
 * nand_read_data_op(), nand_select_target(), nand_deselect_target(),
 * register_mtd_user(), unregister_mtd_user(), __get_mtd_device(),
 * __put_mtd_device(). Raw command/address/data operations go to
 * chip->controller->ops->exec_op(), which is what the core's internal
 * nand_exec_op() does.
 *
 * Restart and panic (SPEC §5.3): a restart handler and a panic notifier
 * write level 0 through ctrr_pio.c, which drives the controller's
 * registers directly (an own mapping of sunxi_nand's register window) by
 * polling with a time budget. They take no lock and call nothing that can
 * sleep.
 *
 * Locking order: mtd_table_mutex (MTD notifier context) -> ctrr.lock ->
 * chip->lock -> chip->controller->lock. The last two are taken like
 * nand_get_device() does. setup_read_retry() and the ECC read wrappers are
 * called by the core with both chip locks held; the level and the counters
 * in ctrr.rr, ctrr.hw and chip->read_retries are only changed under
 * chip->lock. The restart handler and the panic notifier take no lock.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/atomic.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/rawnand.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/printk.h>
#include <linux/rcupdate.h>
#include <linux/reboot.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "ctrr_pio.h"
#include "hynix_rr.h"
#ifdef CTRR_TEST_NFC_EMU
#include "simsunxi_nfc.h"	/* QEMU test build only (test/qemu) */
#endif

#define CTRR_DRIVER	"sunxi_nand"	/* the only controller analysed (SPEC §9.1) */

static char *mtd_sel = "";
module_param_named(mtd, mtd_sel, charp, 0444);
MODULE_PARM_DESC(mtd, "MTD index or name on the NAND chip (default: first matching chip)");

static bool probe_only;
module_param(probe_only, bool, 0444);
MODULE_PARM_DESC(probe_only, "1 = read, validate and print the table, write level 0, do not install read-retry");

static bool readback;
module_param(readback, bool, 0444);
MODULE_PARM_DESC(readback, "1 = also read the registers back with 37h (diagnostic, SPEC section 7)");

static unsigned int boot_blocks = 4;
module_param(boot_blocks, uint, 0444);
MODULE_PARM_DESC(boot_blocks, "the first N erase blocks hold boot0-format data (the boot ROM's SPL area): ECC reads there are not retried (default 4 = partition spl of the ctnand layout; 0 = retry everywhere; SPEC section 5.4)");

enum ctrr_mode {
	CTRR_UNBOUND,	/* no matching chip seen yet */
	CTRR_REFUSED,	/* chip seen, a check failed; nothing installed */
	CTRR_PROBED,	/* probe_only: table valid, not installed */
	CTRR_ENABLED,	/* hook installed */
	CTRR_DETACHED,	/* uninstalled for reboot or removal */
};

static const char * const ctrr_mode_str[] = {
	[CTRR_UNBOUND] = "unbound",
	[CTRR_REFUSED] = "refused",
	[CTRR_PROBED] = "probe_only",
	[CTRR_ENABLED] = "enabled",
	[CTRR_DETACHED] = "detached",
};

typedef int (*ctrr_read_page_t)(struct nand_chip *chip, u8 *buf,
				int oob_required, int page);
typedef int (*ctrr_read_subpage_t)(struct nand_chip *chip, u32 offs,
				   u32 len, u8 *buf, int page);

static struct ctrr {
	struct mutex lock;		/* binding state and debugfs actions */
	enum ctrr_mode mode;
	char reason[128];

	struct mtd_info *mtd;		/* referenced device (a partition) */
	struct nand_chip *chip;		/* valid while mtd is referenced */
	char mtd_name[48];		/* for messages, also after a refusal */

	struct hynix_rr_table table;
	struct hynix_rr_probe probe;
	struct hynix_rr_state rr;	/* under chip->lock */
	u8 regs_before[HYNIX_RR_REGS];
	u8 regs_after[HYNIX_RR_REGS];
	bool have_regs;

	u8 *raw;			/* header + OTP bytes of the last read */
	struct debugfs_blob_wrapper raw_blob;

	ctrr_read_page_t orig_read_page;
	ctrr_read_subpage_t orig_read_subpage;
	unsigned int boot_pages;	/* pages below are not retried (SPEC §5.4) */
	unsigned long boot_skips;	/* under chip->lock */

	struct delayed_work restore_work;
	struct dentry *dbg;

	/* emergency restore (SPEC §5.3); see ctrr_hw_note() */
	int hw;				/* level in the chip as far as known */
	bool pio_ok;			/* bound, table valid, registers mapped */
	struct ctrr_mmio {
		void __iomem *base;	/* our own mapping of the NFC registers */
	} mmio;
	const struct ctrr_pio_ops *pio_ops;
	void *pio_ctx;
	struct ctrr_pio_cfg pio_cfg;
	char pio_reason[96];		/* why the polled path is not usable */
	atomic_t emerg_busy;		/* an emergency restore is running or failed */
	const char *emerg_why;		/* the last one, for debugfs */
	struct ctrr_emerg_report emerg;
} ctrr = {
	.lock = __MUTEX_INITIALIZER(ctrr.lock),
	.hw = HYNIX_RR_LEVEL_UNKNOWN,
	.pio_reason = "not bound",
};

/* --- chip access ---------------------------------------------------------- */

/*
 * Take the chip for a transaction of our own, like the core's
 * nand_get_device() does: chip->lock, then the controller lock, then select
 * the (only) target. A suspended chip is refused with -EBUSY unless
 * @even_if_suspended, which is for the final restore only.
 */
static int ctrr_claim_chip(struct nand_chip *chip, bool even_if_suspended)
{
	mutex_lock(&chip->lock);
	if (chip->suspended && !even_if_suspended) {
		mutex_unlock(&chip->lock);
		return -EBUSY;
	}
	mutex_lock(&chip->controller->lock);
	nand_select_target(chip, 0);
	return 0;
}

static void ctrr_release_chip(struct nand_chip *chip)
{
	nand_deselect_target(chip);
	mutex_unlock(&chip->controller->lock);
	mutex_unlock(&chip->lock);
}

/*
 * One hynix_rr operation as one nand_operation. Command, address and data
 * of a type always go into one operation, and an operation never has a
 * command after an address or data cycle unless it also starts with one:
 * sunxi_nfc_exec_subop() puts the first command it meets into CMD1, which
 * the controller sends before the address (SPEC §9.1).
 */
static unsigned int ctrr_build_instrs(struct nand_chip *chip,
				      const struct hynix_rr_op *op, u8 *buf,
				      struct nand_op_instr *in)
{
	const struct nand_interface_config *conf = nand_get_interface_config(chip);
	/* tADL also covers tWHR (address to data in) for 37h: tADL >= tWHR */
	unsigned int t_adl = NAND_COMMON_TIMING_NS(conf, tADL_min);
	unsigned int t_wb = NAND_COMMON_TIMING_NS(conf, tWB_max);
	unsigned int t_rst = NAND_COMMON_TIMING_MS(conf, tRST_max);

	switch (op->type) {
	case HYNIX_RR_OP_CMD:
		in[0] = (struct nand_op_instr)NAND_OP_CMD(op->cmd, 0);
		return 1;
	case HYNIX_RR_OP_CMD_WAIT:
		in[0] = (struct nand_op_instr)NAND_OP_CMD(op->cmd, t_wb);
		in[1] = (struct nand_op_instr)NAND_OP_WAIT_RDY(t_rst, 0);
		return 2;
	case HYNIX_RR_OP_CMD_ADDR_DOUT:
		in[0] = (struct nand_op_instr)NAND_OP_CMD(op->cmd, 0);
		in[1] = (struct nand_op_instr)NAND_OP_ADDR(1, &op->addr, t_adl);
		in[2] = (struct nand_op_instr)NAND_OP_8BIT_DATA_OUT(1, &op->data, 0);
		return 3;
	case HYNIX_RR_OP_ADDR:
		in[0] = (struct nand_op_instr)NAND_OP_ADDR(1, &op->addr, t_adl);
		return 1;
	case HYNIX_RR_OP_DOUT:
		in[0] = (struct nand_op_instr)NAND_OP_8BIT_DATA_OUT(1, &op->data, 0);
		return 1;
	case HYNIX_RR_OP_CMD_ADDR_DIN:
		in[0] = (struct nand_op_instr)NAND_OP_CMD(op->cmd, 0);
		in[1] = (struct nand_op_instr)NAND_OP_ADDR(1, &op->addr, t_adl);
		in[2] = (struct nand_op_instr)NAND_OP_8BIT_DATA_IN(op->len, buf, 0);
		return 3;
	default:
		return 0;
	}
}

static int ctrr_exec_op(struct nand_chip *chip, const struct hynix_rr_op *op,
			u8 *buf, bool check_only)
{
	struct nand_op_instr instrs[3];
	struct nand_operation nop = {
		.cs = chip->cur_cs,
		.instrs = instrs,
	};

	switch (op->type) {
	case HYNIX_RR_OP_RESET:		/* FFh, wait ready */
		return check_only ? 0 : nand_reset_op(chip);
	case HYNIX_RR_OP_READ_PAGE:	/* 00h, 5 address cycles, 30h, wait, data */
		return check_only ? 0 :
			nand_read_page_op(chip, op->page, 0, buf, op->len);
	case HYNIX_RR_OP_DIN:
		return nand_read_data_op(chip, buf, op->len, false, check_only);
	default:
		nop.ninstrs = ctrr_build_instrs(chip, op, buf, instrs);
		if (!nop.ninstrs)
			return -EINVAL;
		return chip->controller->ops->exec_op(chip, &nop, check_only);
	}
}

/*
 * ctrr.hw is the level the emergency path (SPEC §5.3) reads, without a
 * lock, on a CPU that has stopped the others. It is only written with the
 * chip claimed: HYNIX_RR_LEVEL_UNKNOWN before any operation that can change
 * a register (ctrr_io_exec()), the level once the write is complete. The
 * wmb() there completes the store before the operation reaches the chip,
 * so 0 seen by the emergency path means the registers hold level 0; any
 * other value, or a stale one, only costs a restore that was not needed.
 * The emergency path itself stores 0 after it has written level 0.
 */
static void ctrr_hw_note(int level)
{
	WRITE_ONCE(ctrr.hw, level);
}

static int ctrr_io_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	if (ctrr_op_may_change_regs(op) &&
	    READ_ONCE(ctrr.hw) != HYNIX_RR_LEVEL_UNKNOWN) {
		ctrr_hw_note(HYNIX_RR_LEVEL_UNKNOWN);
		wmb();	/* the store completes before the chip sees the operation */
	}
	return ctrr_exec_op(ctx, op, buf, false);
}

static struct hynix_rr_io ctrr_io(struct nand_chip *chip)
{
	return (struct hynix_rr_io){ .exec = ctrr_io_exec, .ctx = chip };
}

/*
 * Ask the controller, without touching the bus, whether it accepts every
 * operation type this module can send (exec_op with check_only). The 37h
 * read-back comes last and is only asked for with readback=1.
 */
static int ctrr_preflight(struct nand_chip *chip)
{
	static const struct hynix_rr_op probes[] = {
		{ .type = HYNIX_RR_OP_CMD, .cmd = HYNIX_RR_CMD_APPLY },
		{ .type = HYNIX_RR_OP_CMD_WAIT, .cmd = HYNIX_RR_CMD_OTP_EXIT },
		{ .type = HYNIX_RR_OP_CMD_ADDR_DOUT, .cmd = HYNIX_RR_CMD_SET_PARAM },
		{ .type = HYNIX_RR_OP_ADDR },
		{ .type = HYNIX_RR_OP_DOUT },
		{ .type = HYNIX_RR_OP_DIN, .len = HYNIX_RR_OTP_BYTES },
		{ .type = HYNIX_RR_OP_CMD_ADDR_DIN, .cmd = HYNIX_RR_CMD_GET_PARAM,
		  .len = 1 },
	};
	u8 dummy[1];
	unsigned int i, n = ARRAY_SIZE(probes) - (readback ? 0 : 1);
	int ret;

	for (i = 0; i < n; i++) {
		ret = ctrr_exec_op(chip, &probes[i], dummy, true);
		if (ret)
			return ret;
	}
	return 0;
}

/* --- hooks called by the NAND core (both chip locks held) --------------- */

/*
 * The core does not go back to mode 0 when a read or a register write fails
 * inside a retry sequence. Have the restore work do it as soon as the core
 * has released the chip (SPEC §5.2).
 */
static void ctrr_queue_restore(unsigned long delay)
{
	mod_delayed_work(system_wq, &ctrr.restore_work, delay);
}

static int ctrr_setup_read_retry(struct nand_chip *chip, int level)
{
	struct hynix_rr_io io = ctrr_io(chip);
	int ret;

	ret = hynix_rr_setup_read_retry(&io, &ctrr.table, &ctrr.rr, level);
	ctrr_hw_note(ctrr.rr.level);
	if (ret) {
		pr_err_ratelimited("setting level %d failed (%d), level 0 will be restored\n",
				   level, ret);
		ctrr_queue_restore(0);
	}
	return ret;
}

/*
 * SPEC §5.4: no read-retry in the boot0 area. nand_do_read_ops() retries a
 * page while retry_mode + 1 < chip->read_retries and reads that field
 * after this read returns, with the chip still claimed. A page of the boot0
 * area gets 1: an ECC failure there ends exactly as without read-retry
 * (the page counts as failed, the next page is read, -EBADMSG at the end).
 */
static bool ctrr_limit_retry(struct nand_chip *chip, int page)
{
	bool boot = (unsigned int)page < ctrr.boot_pages;

	chip->read_retries = boot ? 1 : HYNIX_RR_LEVELS;
	return boot;
}

/*
 * Observation only: report each ECC read to the accounting, so that the
 * outcome of the last level (recovered or exhausted) and core aborts that
 * leave the chip at a retry level are known. Data and return value pass
 * through unchanged.
 */
static void ctrr_note_read(struct nand_chip *chip, int ret,
			   unsigned int failed_before, int page, bool boot)
{
	enum hynix_rr_read_result r;

	if (ret < 0)
		r = HYNIX_RR_READ_IO_ERR;
	else if (nand_to_mtd(chip)->ecc_stats.failed != failed_before)
		r = HYNIX_RR_READ_ECC_FAIL;
	else
		r = HYNIX_RR_READ_OK;
	hynix_rr_note_read(&ctrr.rr, r);
	if (r == HYNIX_RR_READ_IO_ERR && ctrr.rr.stale)
		ctrr_queue_restore(0);
	if (boot && r == HYNIX_RR_READ_ECC_FAIL) {
		ctrr.boot_skips++;
		pr_notice_once("ECC read of page %d in the boot0 area failed, not retried (boot0 format, SPEC 5.4)\n",
			       page);
	}
}

static int ctrr_read_page(struct nand_chip *chip, u8 *buf, int oob_required,
			  int page)
{
	unsigned int failed = nand_to_mtd(chip)->ecc_stats.failed;
	bool boot = ctrr_limit_retry(chip, page);
	int ret = ctrr.orig_read_page(chip, buf, oob_required, page);

	ctrr_note_read(chip, ret, failed, page, boot);
	return ret;
}

static int ctrr_read_subpage(struct nand_chip *chip, u32 offs, u32 len,
			     u8 *buf, int page)
{
	unsigned int failed = nand_to_mtd(chip)->ecc_stats.failed;
	bool boot = ctrr_limit_retry(chip, page);
	int ret = ctrr.orig_read_subpage(chip, offs, len, buf, page);

	ctrr_note_read(chip, ret, failed, page, boot);
	return ret;
}

/* call with the chip claimed */
static void ctrr_install(struct nand_chip *chip)
{
	u64 pages = (u64)boot_blocks << (chip->phys_erase_shift - chip->page_shift);

	ctrr.boot_pages = min_t(u64, pages, (u64)chip->pagemask + 1);
	ctrr.boot_skips = 0;
	hynix_rr_state_init(&ctrr.rr);
	ctrr.orig_read_page = chip->ecc.read_page;
	ctrr.orig_read_subpage = chip->ecc.read_subpage;
	chip->ecc.read_page = ctrr_read_page;
	if (ctrr.orig_read_subpage)
		chip->ecc.read_subpage = ctrr_read_subpage;
	chip->ops.setup_read_retry = ctrr_setup_read_retry;
	chip->read_retries = HYNIX_RR_LEVELS;
}

/*
 * Call with the chip claimed. Each pointer is only put back if it is still
 * ours; anything else would mean a second user patched the chip after us.
 */
static void ctrr_uninstall(struct nand_chip *chip)
{
	chip->read_retries = 0;
	if (chip->ops.setup_read_retry == ctrr_setup_read_retry)
		chip->ops.setup_read_retry = NULL;
	else
		pr_err("setup_read_retry was replaced by someone else\n");
	if (chip->ecc.read_page == ctrr_read_page)
		chip->ecc.read_page = ctrr.orig_read_page;
	else
		pr_err("ecc.read_page was replaced by someone else\n");
	if (ctrr.orig_read_subpage) {
		if (chip->ecc.read_subpage == ctrr_read_subpage)
			chip->ecc.read_subpage = ctrr.orig_read_subpage;
		else
			pr_err("ecc.read_subpage was replaced by someone else\n");
	}
}

/*
 * A level written by the module itself, not by the core: SPEC §5.2 restore
 * for level 0 (always sent, whatever level is tracked), a plain level write
 * otherwise (force_level). Call with the chip claimed.
 */
static int ctrr_write_level(struct nand_chip *chip, unsigned int level)
{
	struct hynix_rr_io io = ctrr_io(chip);
	int ret;

	if (level)
		ret = hynix_rr_write_level(&io, &ctrr.table, level);
	else
		ret = hynix_rr_restore_defaults(&io, &ctrr.table);
	hynix_rr_note_set(&ctrr.rr, level, !ret, HYNIX_RR_BY_MODULE);
	ctrr_hw_note(ctrr.rr.level);
	return ret;
}

/* Queued by ctrr_queue_restore(); runs once the core has released the chip */
static void ctrr_restore_fn(struct work_struct *work)
{
	struct nand_chip *chip = READ_ONCE(ctrr.chip);
	int ret;

	if (!chip)
		return;
	if (ctrr_claim_chip(chip, false)) {
		ctrr_queue_restore(HZ);		/* suspended: try again later */
		return;
	}
	/* nothing to do if a later sequence of the core already ended at 0 */
	if (chip->ops.setup_read_retry == ctrr_setup_read_retry &&
	    ctrr.rr.level != 0) {
		ret = ctrr_write_level(chip, 0);
		if (ret)
			pr_err_ratelimited("restoring level 0 after an aborted retry failed (%d)\n",
					   ret);
		else
			pr_warn_ratelimited("restored level 0 after an aborted retry sequence\n");
	}
	ctrr_release_chip(chip);
}

/* --- emergency restore: restart and panic (SPEC §5.3) ---------------------- */

static void __iomem *ctrr_mmio_reg(void *ctx, unsigned int off)
{
	const struct ctrr_mmio *mmio = ctx;

	return mmio->base + off;
}

static u32 ctrr_mmio_readl(void *ctx, unsigned int off)
{
	return readl(ctrr_mmio_reg(ctx, off));
}

static void ctrr_mmio_writel(void *ctx, unsigned int off, u32 val)
{
	writel(val, ctrr_mmio_reg(ctx, off));
}

static u8 ctrr_mmio_readb(void *ctx, unsigned int off)
{
	return readb(ctrr_mmio_reg(ctx, off));
}

static void ctrr_mmio_writeb(void *ctx, unsigned int off, u8 val)
{
	writeb(val, ctrr_mmio_reg(ctx, off));
}

static void ctrr_mmio_udelay(void *ctx, unsigned int us)
{
	udelay(us);
}

static const struct ctrr_pio_ops ctrr_mmio_ops = {
	.rd32 = ctrr_mmio_readl,
	.wr32 = ctrr_mmio_writel,
	.rd8 = ctrr_mmio_readb,
	.wr8 = ctrr_mmio_writeb,
	.delay_us = ctrr_mmio_udelay,
};

static __printf(1, 2) int ctrr_pio_refuse(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(ctrr.pio_reason, sizeof(ctrr.pio_reason), fmt, ap);
	va_end(ap);
	return -ENODEV;
}

#ifdef CTRR_TEST_NFC_EMU
/* QEMU test build: simsunxi passes its register model in the platform data */
static int ctrr_pio_map(struct device *parent, struct nand_chip *chip,
			u32 *cs, u32 *rb)
{
	const struct simsunxi_nfc *emu = dev_get_platdata(parent);

	if (!emu)
		return ctrr_pio_refuse("no emulated controller");
	ctrr.pio_ops = emu->ops;
	ctrr.pio_ctx = emu->ctx;
	*cs = emu->cs;
	*rb = emu->rb;
	return 0;
}

static void ctrr_pio_unmap(void)
{
}
#else
/*
 * Map the controller's registers a second time (sunxi_nand keeps its own
 * mapping private) and find the chip select and R/B line of the chip in
 * the device tree, as sunxi_nand_chip_init() does.
 */
static int ctrr_pio_map(struct device *parent, struct nand_chip *chip,
			u32 *cs, u32 *rb)
{
	struct device_node *np = nand_get_flash_node(chip);
	struct resource *res;

	if (!np || of_property_read_u32_index(np, "reg", 0, cs))
		return ctrr_pio_refuse("no chip select in the device tree");
	if (of_property_read_u32_index(np, "allwinner,rb", 0, rb) || *rb > 1)
		return ctrr_pio_refuse("no R/B line (allwinner,rb) in the device tree");
	if (!dev_is_platform(parent))
		return ctrr_pio_refuse("controller is not a platform device");
	res = platform_get_resource(to_platform_device(parent), IORESOURCE_MEM, 0);
	if (!res || resource_size(res) < CTRR_NFC_MAP_SIZE)
		return ctrr_pio_refuse("no register window");
	ctrr.mmio.base = ioremap(res->start, CTRR_NFC_MAP_SIZE);
	if (!ctrr.mmio.base)
		return ctrr_pio_refuse("cannot map the registers");
	ctrr.pio_ops = &ctrr_mmio_ops;
	ctrr.pio_ctx = &ctrr.mmio;
	return 0;
}

static void ctrr_pio_unmap(void)
{
	if (ctrr.mmio.base)
		iounmap(ctrr.mmio.base);
	ctrr.mmio.base = NULL;
}
#endif

/*
 * Make the polled path usable. Called after a successful probe with the
 * chip claimed: the controller registers still hold sunxi_nand's set-up for
 * this chip (sunxi_nfc_select_chip() ran for every operation of the probe),
 * and nothing else can use the controller now. They are checked against
 * the device tree before they are trusted.
 */
static void ctrr_pio_attach(struct mtd_info *master, struct nand_chip *chip)
{
	struct ctrr_pio_cfg *cfg = &ctrr.pio_cfg;
	u32 cs = 0, rb = 0;

	if (ctrr_pio_map(master->dev.parent, chip, &cs, &rb))
		goto off;
	cfg->ctl = ctrr.pio_ops->rd32(ctrr.pio_ctx, CTRR_NFC_CTL);
	cfg->timing_ctl = ctrr.pio_ops->rd32(ctrr.pio_ctx, CTRR_NFC_TIMING_CTL);
	cfg->timing_cfg = ctrr.pio_ops->rd32(ctrr.pio_ctx, CTRR_NFC_TIMING_CFG);
	cfg->rb = rb;
	if (ctrr_pio_check_cfg(cfg, cs)) {
		ctrr_pio_refuse("controller CTL %08x does not select CE%u with R/B %u",
				cfg->ctl, cs, rb);
		goto unmap;
	}
	atomic_set(&ctrr.emerg_busy, 0);
	ctrr.pio_reason[0] = 0;
	WRITE_ONCE(ctrr.pio_ok, true);
	pr_info("emergency restore ready: NFC CTL %08x, CE%u, R/B %u\n",
		cfg->ctl, cs, rb);
	return;

unmap:
	ctrr_pio_unmap();
off:
	pr_warn("emergency restore unavailable: %s. A restart or panic inside a retry sequence can leave the chip at a retry level (SPEC 5.3)\n",
		ctrr.pio_reason);
}

/* Called before the reference to the device is dropped */
static void ctrr_pio_detach(void)
{
	if (!READ_ONCE(ctrr.pio_ok))
		return;
	WRITE_ONCE(ctrr.pio_ok, false);
	ctrr_pio_refuse("not bound");
	synchronize_rcu();	/* a restart handler or panic notifier still running */
	ctrr_pio_unmap();
}

static void ctrr_log_emergency(const char *why, const struct ctrr_emerg_report *r)
{
	char lv[12];

	if (r->level < 0)
		strscpy(lv, "unknown", sizeof(lv));
	else
		snprintf(lv, sizeof(lv), "%d", r->level);
	if (r->ret) {
		pr_emerg("%s: chip at level %s; writing level 0 FAILED at \"%s\" (%d) after %u us%s%s%s%s. Power-cycle the board: a warm reset keeps the level\n",
			 why, lv, r->failed ? r->failed : "?", r->ret, r->spent_us,
			 r->nfc_busy ? ", controller was busy" : "",
			 r->nfc_reset ? ", controller reset" : "",
			 r->chip_busy ? ", chip was busy" : "",
			 r->chip_stuck ? ", chip stayed busy" : "");
		return;
	}
	pr_emerg("%s: chip was at level %s; level 0 written in %u us%s%s%s%s; read back %*ph (%s)\n",
		 why, lv, r->spent_us,
		 r->nfc_busy ? ", controller was busy" : "",
		 r->nfc_reset ? ", controller reset" : "",
		 r->chip_busy ? ", chip was busy" : "",
		 r->chip_stuck ? ", chip stayed busy, reset anyway" : "",
		 HYNIX_RR_REGS, r->regs,
		 r->readback_ret ? "read-back failed" :
		 r->readback_ok ? "level 0" : "NOT level 0");
}

/*
 * The emergency restore. Runs on a CPU that has stopped the others (or, from
 * debugfs, with the chip claimed): no lock, nothing that sleeps; every wait
 * is bounded by CTRR_PIO_BUDGET_US. Does nothing when the chip is known to
 * be at level 0. A failed attempt is not repeated, so a restart after a
 * panic waits at most once.
 */
static void ctrr_emergency(const char *why)
{
	struct ctrr_pio pio;
	int level, ret;

	smp_mb();	/* see the latest ctrr.hw of a stopped CPU */
	if (!READ_ONCE(ctrr.pio_ok))
		return;
	level = READ_ONCE(ctrr.hw);
	if (!level) {
		pr_info("%s: chip at level 0, nothing to restore\n", why);
		return;
	}
	if (atomic_xchg(&ctrr.emerg_busy, 1))
		return;
	ctrr_pio_init(&pio, ctrr.pio_ops, ctrr.pio_ctx, &ctrr.pio_cfg,
		      CTRR_PIO_BUDGET_US);
	ret = ctrr_emergency_restore(&pio, &ctrr.table, level, &ctrr.emerg);
	ctrr.emerg_why = why;
	if (!ret) {
		ctrr_hw_note(0);
		atomic_set(&ctrr.emerg_busy, 0);
	}
	ctrr_log_emergency(why, &ctrr.emerg);
}

/*
 * Restart handlers run last in machine_restart(), after the reboot
 * notifiers (if any ran), with interrupts off and the other CPUs stopped:
 * reboot, reboot -f, emergency_restart() (sysrq-b, panic with panic=N).
 * Priority 255 runs this before every handler that resets the SoC
 * (sunxi-wdt 128, PSCI 129); NOTIFY_DONE lets them run.
 */
static int ctrr_restart(struct notifier_block *nb, unsigned long mode,
			void *cmd)
{
	ctrr_emergency("restart");
	return NOTIFY_DONE;
}

static struct notifier_block ctrr_restart_nb = {
	.notifier_call = ctrr_restart,
	.priority = 255,
};

/*
 * panic() calls its notifiers after stopping the other CPUs, also when it
 * will not restart (panic=0): then only the hardware watchdog resets the
 * board, and no restart handler runs.
 */
static int ctrr_panic(struct notifier_block *nb, unsigned long action,
		      void *data)
{
	ctrr_emergency("panic");
	return NOTIFY_DONE;
}

static struct notifier_block ctrr_panic_nb = {
	.notifier_call = ctrr_panic,
	.priority = 255,
};

/* --- binding ---------------------------------------------------------------- */

static __printf(1, 2) void ctrr_set_reason(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(ctrr.reason, sizeof(ctrr.reason), fmt, ap);
	va_end(ap);
}

/* Is @mtd the one the mtd= parameter names? An empty parameter matches all. */
static bool ctrr_selected(struct mtd_info *mtd)
{
	unsigned int idx;

	if (!mtd_sel || !mtd_sel[0])
		return true;
	if (!kstrtouint(mtd_sel, 0, &idx))
		return mtd->index == idx;
	return mtd->name && !strcmp(mtd->name, mtd_sel);
}

/* Is the master a raw NAND chip of sunxi_nand with this chip's ID and model? */
static const char *ctrr_identity(struct mtd_info *master)
{
	struct device *parent = master->dev.parent;
	struct nand_chip *chip;

	if (!mtd_type_is_nand(master))
		return "not a NAND device";
	if (!parent || !parent->driver ||
	    strcmp(dev_driver_string(parent), CTRR_DRIVER))
		return "not a " CTRR_DRIVER " device";
	/* sunxi_nand embeds the master mtd_info in a struct nand_chip */
	chip = mtd_to_nand(master);
	if (!hynix_rr_id_matches(chip->id.data, chip->id.len))
		return "chip ID is not ad de 94 da 74 c4";
	if (!hynix_rr_model_matches(chip->parameters.model))
		return "model is not H27UCG8T2ATR";
	return NULL;
}

/* SPEC §1: what must hold before anything is sent to the chip */
static const char *ctrr_preconditions(struct nand_chip *chip)
{
	struct mtd_info *mtd = nand_to_mtd(chip);

	if (!(chip->options & NAND_NEED_SCRAMBLING))
		return "NAND_NEED_SCRAMBLING is not set";
	if (nanddev_ntargets(&chip->base) != 1)
		return "more than one target";
	if (nanddev_bits_per_cell(&chip->base) != 2 ||
	    !hynix_rr_geometry_matches(mtd->writesize, mtd->oobsize,
				       mtd->erasesize))
		return "unexpected geometry";
	if (!chip->controller || !chip->controller->ops ||
	    !chip->controller->ops->exec_op)
		return "controller has no exec_op";
	if (chip->controller->supported_op.cont_read)
		return "controller uses continuous reads";
	if (chip->ecc.engine_type != NAND_ECC_ENGINE_TYPE_ON_HOST ||
	    !chip->ecc.read_page)
		return "ECC is not the controller's on-host engine";
	if (chip->ops.setup_read_retry || chip->read_retries)
		return "read-retry is already installed";
	return NULL;
}

static void ctrr_log_table(void)
{
	unsigned int l;

	pr_info("table: registers    %*ph\n", HYNIX_RR_REGS, hynix_rr_reg_addr);
	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		pr_info("table: level %u%s %*ph\n", l, l ? "        " : " default",
			HYNIX_RR_REGS, ctrr.table.val[l]);
}

/* SPEC §8: say loudly why read-retry stays off, with the evidence */
static void ctrr_log_refusal(void)
{
	const struct hynix_rr_parse_info *pi = &ctrr.probe.info;

	pr_err("REFUSED on %s: %s. Read-retry is NOT enabled.\n",
	       ctrr.mtd_name, ctrr.reason);
	if (!ctrr.probe.attempts)
		return;
	pr_err("OTP: %u attempt(s), %u with a bus error; last table read: header %02x %02x, intact copies %02x, first bad byte per copy %*ph\n",
	       ctrr.probe.attempts, ctrr.probe.bus_errors, pi->hdr[0],
	       pi->hdr[1], pi->intact_mask, HYNIX_RR_COPIES, pi->first_bad);
	print_hex_dump(KERN_ERR, KBUILD_MODNAME ": copy 0: ", DUMP_PREFIX_OFFSET,
		       16, 1, ctrr.raw + HYNIX_RR_HDR_BYTES, HYNIX_RR_COPY_BYTES,
		       false);
	pr_err("the OTP entry wrote registers FFh=40h and CCh=4Dh; no level was written afterwards. Power-cycle the board to be sure of the default registers.\n");
}

/*
 * Read and validate the table, write level 0 and, unless probe_only, install
 * the hooks (SPEC §3-§5.1). Call with the chip claimed. On failure
 * ctrr.reason says why and nothing is installed.
 */
static int ctrr_probe_chip(struct nand_chip *chip)
{
	struct hynix_rr_io io = ctrr_io(chip);
	int ret;

	ret = ctrr_preflight(chip);
	if (ret) {
		ctrr_set_reason("controller rejects a needed operation (%d); nothing was sent",
				ret);
		return ret;
	}
	if (readback && !hynix_rr_read_regs(&io, ctrr.regs_before))
		ctrr.have_regs = true;

	ret = hynix_rr_init_chip(&io, ctrr.raw, ctrr.raw + HYNIX_RR_HDR_BYTES,
				 &ctrr.table, &ctrr.probe);
	if (ret == -EBADMSG) {
		ctrr_set_reason("OTP table invalid: %s",
				hynix_rr_verdict_str(ctrr.probe.info.verdict));
		return ret;
	} else if (ret) {
		ctrr_set_reason("bus error %d during OTP read or level-0 write (%u of %u attempts with a bus error)",
				ret, ctrr.probe.bus_errors, ctrr.probe.attempts);
		return ret;
	}

	if (readback) {
		ret = hynix_rr_read_regs(&io, ctrr.regs_after);
		ctrr.have_regs = ctrr.have_regs && !ret;
		if (ret || memcmp(ctrr.regs_after, ctrr.table.val[0], HYNIX_RR_REGS)) {
			ctrr_set_reason("read-back after writing level 0 is %*ph, expected %*ph",
					HYNIX_RR_REGS, ctrr.regs_after,
					HYNIX_RR_REGS, ctrr.table.val[0]);
			return -EIO;
		}
	}

	hynix_rr_state_init(&ctrr.rr);
	ctrr_hw_note(0);
	if (!probe_only)
		ctrr_install(chip);
	return 0;
}

/*
 * Bind to @mtd (called with mtd_table_mutex and ctrr.lock held). Sends
 * nothing to the chip unless every identity and precondition check passed
 * and the controller accepted every operation type in check-only mode.
 */
static void ctrr_bind(struct mtd_info *mtd)
{
	struct mtd_info *master = mtd_get_master(mtd);
	bool explicit = mtd_sel && mtd_sel[0];
	struct nand_chip *chip;
	const char *why;
	int ret;

	why = ctrr_identity(master);
	if (why && !explicit) {
		/* auto-selection: some other device, keep waiting for ours */
		pr_debug("skipping mtd%d '%s': %s\n", mtd->index, mtd->name, why);
		return;
	}
	snprintf(ctrr.mtd_name, sizeof(ctrr.mtd_name), "mtd%d '%s'",
		 mtd->index, mtd->name);
	if (why) {
		ctrr_set_reason("%s", why);
		goto refuse;
	}
	chip = mtd_to_nand(master);

	why = ctrr_preconditions(chip);
	if (why) {
		ctrr_set_reason("%s", why);
		goto refuse;
	}
	ret = __get_mtd_device(mtd);
	if (ret) {
		ctrr_set_reason("cannot reference the device (%d)", ret);
		goto refuse;
	}
	if (ctrr_claim_chip(chip, false)) {
		__put_mtd_device(mtd);
		ctrr_set_reason("chip is suspended");
		goto refuse;
	}
	ctrr.mtd = mtd;
	WRITE_ONCE(ctrr.chip, chip);
	ret = ctrr_probe_chip(chip);
	if (!ret)
		ctrr_pio_attach(master, chip);
	ctrr_release_chip(chip);
	if (ret) {
		WRITE_ONCE(ctrr.chip, NULL);
		ctrr.mtd = NULL;
		__put_mtd_device(mtd);
		goto refuse;
	}

	ctrr.mode = probe_only ? CTRR_PROBED : CTRR_ENABLED;
	pr_info("%s (master %s, %s): OTP table valid (attempt %u, intact copies %02x, using copy %u)\n",
		ctrr.mtd_name, master->name, chip->parameters.model,
		ctrr.probe.attempts, ctrr.probe.info.intact_mask,
		ctrr.probe.info.used_copy);
	if (ctrr.probe.bus_errors)
		pr_warn("%u earlier OTP read attempt(s) ended with a bus error (last %d)\n",
			ctrr.probe.bus_errors, ctrr.probe.bus_error);
	ctrr_log_table();
	if (ctrr.have_regs)
		pr_info("registers before %*ph, after %*ph\n", HYNIX_RR_REGS,
			ctrr.regs_before, HYNIX_RR_REGS, ctrr.regs_after);
	if (probe_only)
		pr_warn("probe_only: level 0 written, read-retry NOT enabled\n");
	else
		pr_info("read-retry enabled: %d levels, level 0 written\n",
			HYNIX_RR_LEVELS);
	return;

refuse:
	ctrr.mode = CTRR_REFUSED;
	ctrr_log_refusal();
}

/*
 * Uninstall, write level 0 and (unless @keep_ref) drop the reference.
 * Called with ctrr.lock held. Dropping the reference happens only from the
 * MTD remove notifier, with mtd_table_mutex held, hence __put_mtd_device().
 */
static void ctrr_unbind(bool keep_ref, enum ctrr_mode new_mode)
{
	struct nand_chip *chip = ctrr.chip;
	int ret;

	if (chip && (ctrr.mode == CTRR_ENABLED || ctrr.mode == CTRR_PROBED)) {
		/* last chance to restore: also on a suspended chip */
		ctrr_claim_chip(chip, true);
		if (ctrr.mode == CTRR_ENABLED)
			ctrr_uninstall(chip);
		ret = ctrr_write_level(chip, 0);
		ctrr_release_chip(chip);
		if (ret)
			pr_err("restoring level 0 failed (%d)\n", ret);
		else
			pr_info("level 0 restored, read-retry removed\n");
		ctrr.mode = new_mode;
	}
	/* uninstalled: nothing can queue the work any more */
	cancel_delayed_work_sync(&ctrr.restore_work);
	if (!keep_ref && chip) {
		ctrr_pio_detach();
		WRITE_ONCE(ctrr.chip, NULL);
		__put_mtd_device(ctrr.mtd);
		ctrr.mtd = NULL;
	}
}

static void ctrr_mtd_add(struct mtd_info *mtd)
{
	mutex_lock(&ctrr.lock);
	if (ctrr.mode == CTRR_UNBOUND && ctrr_selected(mtd))
		ctrr_bind(mtd);
	mutex_unlock(&ctrr.lock);
}

static void ctrr_mtd_remove(struct mtd_info *mtd)
{
	mutex_lock(&ctrr.lock);
	if (ctrr.chip && mtd == ctrr.mtd)
		ctrr_unbind(false, CTRR_DETACHED);
	mutex_unlock(&ctrr.lock);
}

static struct mtd_notifier ctrr_notifier = {
	.add = ctrr_mtd_add,
	.remove = ctrr_mtd_remove,
};

/*
 * Reboot, halt, power-off and kexec: write level 0 and uninstall, so that
 * the boot ROM, SPL and U-Boot read with default thresholds. Priority 1 runs
 * this before the MTD core's own notifier suspends the chip. Not called by
 * emergency_restart() or on panic: the restart handler and the panic
 * notifier cover those (SPEC §5.3).
 */
static int ctrr_reboot(struct notifier_block *nb, unsigned long action,
		       void *data)
{
	mutex_lock(&ctrr.lock);
	ctrr_unbind(true, CTRR_DETACHED);
	mutex_unlock(&ctrr.lock);
	return NOTIFY_DONE;
}

static struct notifier_block ctrr_reboot_nb = {
	.notifier_call = ctrr_reboot,
	.priority = 1,
};

/* --- debugfs ---------------------------------------------------------------- */

static int state_show(struct seq_file *s, void *unused)
{
	const struct hynix_rr_parse_info *pi = &ctrr.probe.info;

	mutex_lock(&ctrr.lock);
	seq_printf(s, "mode        %s\n", ctrr_mode_str[ctrr.mode]);
	if (ctrr.reason[0])
		seq_printf(s, "reason      %s\n", ctrr.reason);
	seq_printf(s, "mtd         %s\n", ctrr.mtd_name[0] ? ctrr.mtd_name : "-");
	if (ctrr.chip)
		seq_printf(s, "chip        %*ph %s\n", ctrr.chip->id.len,
			   ctrr.chip->id.data, ctrr.chip->parameters.model);
	seq_printf(s, "probe_only  %d\nreadback    %d\n", probe_only, readback);
	if (ctrr.probe.attempts) {
		seq_printf(s, "otp         attempts %u, bus errors %u (last %d), verdict \"%s\"\n",
			   ctrr.probe.attempts, ctrr.probe.bus_errors,
			   ctrr.probe.bus_error,
			   hynix_rr_verdict_str(pi->verdict));
		seq_printf(s, "otp header  %02x %02x\n", pi->hdr[0], pi->hdr[1]);
		seq_printf(s, "copies      intact %02x (%u), used %u, first bad byte %*ph\n",
			   pi->intact_mask, pi->nintact, pi->used_copy,
			   HYNIX_RR_COPIES, pi->first_bad);
	}
	if (ctrr.have_regs)
		seq_printf(s, "regs        before %*ph, after %*ph\n",
			   HYNIX_RR_REGS, ctrr.regs_before,
			   HYNIX_RR_REGS, ctrr.regs_after);
	if (ctrr.chip)
		seq_printf(s, "level       %d\n", READ_ONCE(ctrr.rr.level));
	seq_printf(s, "boot_area   %u blocks, %u pages not retried\n", boot_blocks,
		   ctrr.boot_pages);
	if (READ_ONCE(ctrr.pio_ok))
		seq_printf(s, "emergency   ready (NFC CTL %08x, R/B %u), tracked level %d\n",
			   ctrr.pio_cfg.ctl, ctrr.pio_cfg.rb, READ_ONCE(ctrr.hw));
	else
		seq_printf(s, "emergency   unavailable: %s\n", ctrr.pio_reason);
	if (ctrr.emerg_why) {
		const struct ctrr_emerg_report *r = &ctrr.emerg;

		seq_printf(s, "last        %s: level %d, result %d%s%s, %u us, flags%s%s%s%s, read-back %d %*ph%s\n",
			   ctrr.emerg_why, r->level, r->ret,
			   r->failed ? " at " : "", r->failed ? r->failed : "",
			   r->spent_us, r->nfc_busy ? " nfc-busy" : "",
			   r->nfc_reset ? " nfc-reset" : "",
			   r->chip_busy ? " chip-busy" : "",
			   r->chip_stuck ? " chip-stuck" : "",
			   r->readback_ret, HYNIX_RR_REGS, r->regs,
			   r->readback_ok ? " (level 0)" : "");
	}
	mutex_unlock(&ctrr.lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(state);

static int table_show(struct seq_file *s, void *unused)
{
	unsigned int l;

	mutex_lock(&ctrr.lock);
	if (ctrr.mode == CTRR_ENABLED || ctrr.mode == CTRR_PROBED ||
	    ctrr.mode == CTRR_DETACHED) {
		seq_printf(s, "register %*ph\n", HYNIX_RR_REGS, hynix_rr_reg_addr);
		for (l = 0; l < HYNIX_RR_LEVELS; l++)
			seq_printf(s, "level %u  %*ph\n", l, HYNIX_RR_REGS,
				   ctrr.table.val[l]);
	}
	mutex_unlock(&ctrr.lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(table);

static int stats_show(struct seq_file *s, void *unused)
{
	struct hynix_rr_stats st = { };
	unsigned long boot_skips = 0;
	int level = 0, l;

	mutex_lock(&ctrr.lock);
	if (ctrr.chip) {
		mutex_lock(&ctrr.chip->lock);	/* consistent snapshot */
		st = ctrr.rr.st;
		level = ctrr.rr.level;
		boot_skips = ctrr.boot_skips;
		mutex_unlock(&ctrr.chip->lock);
	}
	mutex_unlock(&ctrr.lock);

	seq_printf(s, "level           %d\n", level);
	seq_printf(s, "sequences       %lu\n", st.sequences);
	seq_printf(s, "attempts        %lu\n", st.attempts);
	seq_printf(s, "recovered       %lu\n", st.recovered);
	seq_puts(s, "recovered_at   ");
	for (l = 1; l < HYNIX_RR_LEVELS; l++)
		seq_printf(s, " %lu", st.recovered_at[l]);
	seq_puts(s, "\n");
	seq_printf(s, "exhausted       %lu\n", st.exhausted);
	seq_printf(s, "io_aborts       %lu\n", st.io_aborts);
	seq_printf(s, "set_errors      %lu\n", st.set_errors);
	seq_printf(s, "set_aborts      %lu\n", st.set_aborts);
	seq_printf(s, "set_skipped     %lu\n", st.set_skipped);
	seq_printf(s, "stale_reads     %lu\n", st.stale_reads);
	seq_printf(s, "stale_restores  %lu\n", st.stale_restores);
	seq_printf(s, "out_of_order    %lu\n", st.out_of_order);
	seq_printf(s, "boot_area_skips %lu\n", boot_skips);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(stats);

/*
 * probe_only bench aid (BENCH-TEST.md step 3): write level N and keep it;
 * 0 restores. Always written, also when N is the level already set.
 */
static ssize_t force_level_write(struct file *f, const char __user *ubuf,
				 size_t len, loff_t *ppos)
{
	struct nand_chip *chip;
	unsigned int level;
	int ret;

	ret = kstrtouint_from_user(ubuf, len, 0, &level);
	if (ret)
		return ret;
	if (level >= HYNIX_RR_LEVELS)
		return -EINVAL;

	mutex_lock(&ctrr.lock);
	chip = ctrr.chip;
	if (ctrr.mode != CTRR_PROBED || !chip) {
		ret = -EPERM;	/* only with probe_only=1 */
		goto out;
	}
	ret = ctrr_claim_chip(chip, false);
	if (ret)
		goto out;
	ret = ctrr_write_level(chip, level);
	ctrr_release_chip(chip);
	pr_info("force_level %u: %d\n", level, ret);
out:
	mutex_unlock(&ctrr.lock);
	return ret ? ret : len;
}

static const struct file_operations force_level_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = force_level_write,
	.llseek = noop_llseek,
};

/*
 * probe_only bench aid (BENCH-TEST.md step 8): run the emergency restore of
 * SPEC §5.3, the code a restart or a panic runs, now, with the chip claimed
 * (so that nothing else uses the controller). Use after force_level.
 */
static ssize_t emergency_restore_write(struct file *f, const char __user *ubuf,
				       size_t len, loff_t *ppos)
{
	struct nand_chip *chip;
	bool go;
	int ret;

	ret = kstrtobool_from_user(ubuf, len, &go);
	if (ret)
		return ret;
	if (!go)
		return len;

	mutex_lock(&ctrr.lock);
	chip = ctrr.chip;
	if (ctrr.mode != CTRR_PROBED || !chip) {
		ret = -EPERM;	/* only with probe_only=1 */
		goto out;
	}
	if (!READ_ONCE(ctrr.pio_ok)) {
		ret = -ENODEV;
		goto out;
	}
	ret = ctrr_claim_chip(chip, false);
	if (ret)
		goto out;
	ctrr.emerg_why = NULL;
	ctrr_emergency("debugfs");
	if (ctrr.emerg_why) {
		ret = ctrr.emerg.ret;
		/* the module's record follows the chip */
		hynix_rr_note_set(&ctrr.rr, 0, !ret, HYNIX_RR_BY_MODULE);
		ctrr_hw_note(ctrr.rr.level);
	} else if (READ_ONCE(ctrr.hw)) {
		ret = -EBUSY;	/* an earlier emergency restore failed */
	}
	ctrr_release_chip(chip);
out:
	mutex_unlock(&ctrr.lock);
	return ret ? ret : len;
}

static const struct file_operations emergency_restore_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = emergency_restore_write,
	.llseek = noop_llseek,
};

/* readback=1: read the eight registers now with 37h */
static int regs_show(struct seq_file *s, void *unused)
{
	u8 regs[HYNIX_RR_REGS];
	struct hynix_rr_io io;
	struct nand_chip *chip;
	int ret, l;

	mutex_lock(&ctrr.lock);
	chip = ctrr.chip;
	ret = -ENODEV;
	if (!chip || (ctrr.mode != CTRR_PROBED && ctrr.mode != CTRR_ENABLED))
		goto out;
	ret = ctrr_claim_chip(chip, false);
	if (ret)
		goto out;
	io = ctrr_io(chip);
	ret = hynix_rr_read_regs(&io, regs);
	ctrr_release_chip(chip);
	if (ret)
		goto out;
	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		if (!memcmp(regs, ctrr.table.val[l], HYNIX_RR_REGS))
			break;
	if (l < HYNIX_RR_LEVELS)
		seq_printf(s, "%*ph (level %d)\n", HYNIX_RR_REGS, regs, l);
	else
		seq_printf(s, "%*ph (no level of the table)\n", HYNIX_RR_REGS, regs);
out:
	mutex_unlock(&ctrr.lock);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(regs);

static void ctrr_debugfs_init(void)
{
	ctrr.dbg = debugfs_create_dir(KBUILD_MODNAME, NULL);
	debugfs_create_file("state", 0444, ctrr.dbg, NULL, &state_fops);
	debugfs_create_file("table", 0444, ctrr.dbg, NULL, &table_fops);
	debugfs_create_file("stats", 0444, ctrr.dbg, NULL, &stats_fops);
	ctrr.raw_blob.data = ctrr.raw;
	ctrr.raw_blob.size = HYNIX_RR_RAW_BYTES;
	debugfs_create_blob("otp_raw", 0400, ctrr.dbg, &ctrr.raw_blob);
	if (probe_only) {
		debugfs_create_file("force_level", 0200, ctrr.dbg, NULL,
				    &force_level_fops);
		debugfs_create_file("emergency_restore", 0200, ctrr.dbg, NULL,
				    &emergency_restore_fops);
	}
	if (readback)
		debugfs_create_file("regs", 0400, ctrr.dbg, NULL, &regs_fops);
}

/* --- module ------------------------------------------------------------------ */

static int __init ctrr_init(void)
{
	int ret;

	ctrr.raw = kzalloc(HYNIX_RR_RAW_BYTES, GFP_KERNEL);
	if (!ctrr.raw)
		return -ENOMEM;
	INIT_DELAYED_WORK(&ctrr.restore_work, ctrr_restore_fn);
	ctrr_debugfs_init();

	ret = register_reboot_notifier(&ctrr_reboot_nb);
	if (ret)
		goto err_dbg;
	ret = register_restart_handler(&ctrr_restart_nb);
	if (ret)
		goto err_reboot;
	atomic_notifier_chain_register(&panic_notifier_list, &ctrr_panic_nb);
	/* calls ctrr_mtd_add() for every existing device, then for new ones */
	register_mtd_user(&ctrr_notifier);

	mutex_lock(&ctrr.lock);
	if (ctrr.mode == CTRR_UNBOUND)
		pr_info("no matching NAND yet (mtd=%s); waiting for it\n",
			mtd_sel && mtd_sel[0] ? mtd_sel : "auto");
	mutex_unlock(&ctrr.lock);
	return 0;

err_reboot:
	unregister_reboot_notifier(&ctrr_reboot_nb);
err_dbg:
	debugfs_remove_recursive(ctrr.dbg);
	kfree(ctrr.raw);
	return ret;
}

static void __exit ctrr_exit(void)
{
	debugfs_remove_recursive(ctrr.dbg);	/* no handler runs after this */
	/* atomic chains: these wait for a running restart/panic call */
	atomic_notifier_chain_unregister(&panic_notifier_list, &ctrr_panic_nb);
	unregister_restart_handler(&ctrr_restart_nb);
	unregister_reboot_notifier(&ctrr_reboot_nb);
	/* calls ctrr_mtd_remove() for every device, so also for ours */
	unregister_mtd_user(&ctrr_notifier);
	cancel_delayed_work_sync(&ctrr.restore_work);
	WARN_ON(ctrr.chip);
	kfree(ctrr.raw);
}

module_init(ctrr_init);
module_exit(ctrr_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vicy-DE <maier_victor@web.de>");
MODULE_DESCRIPTION("Read-retry for SK Hynix H27UCG8T2ATR-BC NAND on sunxi_nand");
MODULE_VERSION("0.2");
