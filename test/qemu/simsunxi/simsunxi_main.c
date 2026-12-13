// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * simsunxi: TEST ONLY. A simulated raw NAND controller that registers as
 * platform driver "sunxi_nand" (no real sunxi_nand may be loaded), so that
 * ctnand_rr can be exercised in a QEMU guest with the real NAND core.
 *
 *  - exec_op() uses sunxi_nand.c's two op parsers verbatim (Linux
 *    6.12.121 / 6.18.38) and encodes each sub-operation into an NFC command
 *    word exactly like sunxi_nfc_exec_subop(). A small NFC emulator turns the
 *    command word into bus cycles in the order the controller sends them
 *    (CMD1, address, then CMD2/wait/data for reads, data/CMD2/wait for
 *    writes) and feeds them to the Hynix bus model (test/hynix_model.c).
 *  - The chip answers READ ID with the H27UCG8T2ATR ID, so nand_scan() picks
 *    the nand_ids.c entry (8 KiB pages, 2 MiB blocks, 640 B OOB,
 *    NAND_NEED_SCRAMBLING).
 *  - ECC reads succeed or fail depending on the read-retry level held in the
 *    model's registers and a per-page mask of good levels.
 *
 *  - A model of the controller's registers (CTL, ST, CMD, RAM0, ...) in
 *    front of the same chip model, handed to the QEMU test build of
 *    ctnand_rr as platform data (simsunxi_nfc.h): the module's emergency
 *    restore (SPEC §5.3) drives it like the real controller, from the
 *    kernel's restart and panic paths. Faults: a DMA page operation left
 *    behind, a stuck controller, a busy chip, R/B stuck low. Every register
 *    use that sunxi_nand would not make around a command is counted.
 *
 * debugfs /sys/kernel/debug/simsunxi/: level, violations, last_violation,
 * program_erase, otp_reads, otp_exits, commits, cycles, reads, trace
 * (every bus cycle since load, one per line, see hm_cycle_str()), the
 * nfc_* fault switches and counters, and hold_chip_lock (a thread takes
 * chip->lock and keeps it). The chip state and the cycles sent since the
 * last read of trace are printed at reboot, restart and panic.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mtd/mtd.h>
#include <linux/mtd/partitions.h>
#include <linux/mtd/rawnand.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sizes.h>

#include "ctrr_pio.h"
#include "hynix_rr.h"
#include "hynix_model.h"
#include "simsunxi_nfc.h"
#include "sunxi_nfc_model.h"

/* NFC_REG_CMD bits, from sunxi_nand.c (same values as SNFC_*) */
#define NFC_CMD(x)		(x)
#define NFC_ADR_NUM(x)		SNFC_ADR_NUM(x)
#define NFC_SEND_ADR		SNFC_SEND_ADR
#define NFC_ACCESS_DIR		SNFC_ACCESS_DIR
#define NFC_DATA_TRANS		SNFC_DATA_TRANS
#define NFC_SEND_CMD1		SNFC_SEND_CMD1
#define NFC_WAIT_FLAG		SNFC_WAIT_FLAG
#define NFC_SEND_CMD2		SNFC_SEND_CMD2
#define NFC_DATA_SWAP_METHOD	SNFC_DATA_SWAP_METHOD
#define NFC_SRAM_SIZE		SNFC_SRAM_SIZE

static char *otp = "good";
module_param(otp, charp, 0444);
MODULE_PARM_DESC(otp, "good | onebad | allbad | header | flat | differ | transient");
static bool norb;
module_param(norb, bool, 0444);
MODULE_PARM_DESC(norb, "use sunxi's no-R/B parser (wait by status polling)");
static bool wrongid;
module_param(wrongid, bool, 0444);
static bool noscramble;
module_param(noscramble, bool, 0444);
static bool trapdemo;
module_param(trapdemo, bool, 0444);
MODULE_PARM_DESC(trapdemo, "at load, send [ADDR CCh, DOUT 4Dh, CMD 16h] as ONE operation and report what reached the chip");

/*
 * Pages with special behaviour (absolute page numbers; the rootfs
 * partition starts at page 2048):
 *   4096 decodes only at level 3, 4097 only at 7, 4098 never,
 *   4099 decodes at levels 2+, but the read at level 1 returns -EIO once,
 *   4100 decodes at levels 1+ (subpage reads use the same rule),
 *   1023 (last page of spl, the boot0 area) and 1024 (first page of uboot)
 *   decode only at level 3.
 */
#define PAGE_L3		4096
#define PAGE_L7		4097
#define PAGE_NEVER	4098
#define PAGE_IOERR	4099
#define PAGE_L1		4100
#define PAGE_BOOT_LAST	1023
#define PAGE_AFTER_BOOT	1024

/* what sunxi_nfc_select_chip() leaves in the registers for CE0, R/B 0 */
#define SIM_NFC_CTL	(CTRR_NFC_EN | CTRR_NFC_CE_SEL(0) | CTRR_NFC_RB_SEL(0) | \
			 (3u << 8))	/* page shift 13 */
#define SIM_TIMING_CTL	0x100
#define SIM_TIMING_CFG	0x7f5

/* register model of the controller, for the polled path only */
struct sim_nfc {
	u32 ctl, st, inten, timing_ctl, timing_cfg, addr_low, addr_high;
	u32 rcmd, cnt, ecc_ctl;
	u8 ram0[CTRR_PIO_MAX_DIN];
	u32 reset_polls;	/* CTL reads until a reset ends */
	bool cmd_hangs;		/* the running command never completes */
	/* faults, set through debugfs */
	bool mid_page;		/* a DMA page operation left behind (applied once) */
	bool stuck;		/* busy until a controller reset */
	u32 busy_polls;		/* busy for this many ST reads */
	u32 rb_busy_polls;	/* R/B low for this many ST reads */
	bool rb_stuck;		/* R/B low for ever */
	/* counters */
	u32 cmds, resets, violations;
	char last_violation[96];
};

struct sim {
	struct nand_controller ctrl;
	struct nand_chip chip;
	struct hm_chip *model;
	struct hynix_rr_table table;
	bool ioerr_done;
	unsigned int reads;
	u8 sram[NFC_SRAM_SIZE];		/* the controller's RAM0; exec_op is serialised */
	unsigned int corrupt_transfers;	/* otp=transient */
	unsigned int trace_mark;	/* cycles already read through debugfs */
	struct sim_nfc nfc;
	struct task_struct *holder;	/* hold_chip_lock */
	struct dentry *dbg;
};

static struct platform_device *sim_pdev;
static struct sim *the_sim;

static u8 page_mask(struct sim *s, int page)
{
	switch (page) {
	case PAGE_L3:
	case PAGE_BOOT_LAST:
	case PAGE_AFTER_BOOT:
		return 0x08;
	case PAGE_L7:
		return 0x80;
	case PAGE_NEVER:
		return 0x00;
	case PAGE_IOERR:
		return 0xfc;
	case PAGE_L1:
		return 0xfe;
	default:
		return 0xff;
	}
}

/* --- NFC emulation ------------------------------------------------------- */

static void nfc_run(struct sim *s, u32 cmd, u32 extcmd, const u32 *addrs,
		    u32 cnt, const u8 *out, u8 *in)
{
	unsigned int i;

	snfc_run(s->model, cmd, extcmd, addrs, cnt, out, in);
	if (in && !(cmd & NFC_ACCESS_DIR) && (cmd & NFC_DATA_TRANS) &&
	    s->corrupt_transfers && cnt == NFC_SRAM_SIZE &&
	    s->model->data_is_otp) {
		s->corrupt_transfers--;
		for (i = 0; i < HYNIX_RR_COPIES; i++)
			in[i * HYNIX_RR_COPY_BYTES + 5] ^= 0x20;
	}
}

/* sunxi_nfc_exec_subop(), with the register writes replaced by nfc_run() */
static int sim_exec_subop(struct nand_chip *nand,
			  const struct nand_subop *subop)
{
	struct sim *s = container_of(nand, struct sim, chip);
	u32 cmd = 0, extcmd = 0, cnt = 0, addrs[2] = { };
	unsigned int i, j, remaining, start;
	const u8 *outbuf = NULL;
	u8 *sram = s->sram;
	void *inbuf = NULL;

	for (i = 0; i < subop->ninstrs; i++) {
		const struct nand_op_instr *instr = &subop->instrs[i];

		switch (instr->type) {
		case NAND_OP_CMD_INSTR:
			if (cmd & NFC_SEND_CMD1) {
				if (WARN_ON(cmd & NFC_SEND_CMD2))
					return -EINVAL;

				cmd |= NFC_SEND_CMD2;
				extcmd |= instr->ctx.cmd.opcode;
			} else {
				cmd |= NFC_SEND_CMD1 |
				       NFC_CMD(instr->ctx.cmd.opcode);
			}
			break;

		case NAND_OP_ADDR_INSTR:
			remaining = nand_subop_get_num_addr_cyc(subop, i);
			start = nand_subop_get_addr_start_off(subop, i);
			for (j = 0; j < 8 && j + start < remaining; j++) {
				u32 addr = instr->ctx.addr.addrs[j + start];

				addrs[j / 4] |= addr << (j % 4) * 8;
			}

			if (j)
				cmd |= NFC_SEND_ADR | NFC_ADR_NUM(j);

			break;

		case NAND_OP_DATA_IN_INSTR:
		case NAND_OP_DATA_OUT_INSTR:
			start = nand_subop_get_data_start_off(subop, i);
			remaining = nand_subop_get_data_len(subop, i);
			cnt = min_t(u32, remaining, NFC_SRAM_SIZE);
			cmd |= NFC_DATA_TRANS | NFC_DATA_SWAP_METHOD;

			if (instr->type == NAND_OP_DATA_OUT_INSTR) {
				cmd |= NFC_ACCESS_DIR;
				memcpy(sram, instr->ctx.data.buf.out + start, cnt);
				outbuf = sram;
			} else {
				inbuf = instr->ctx.data.buf.in + start;
			}

			break;

		case NAND_OP_WAITRDY_INSTR:
			cmd |= NFC_WAIT_FLAG;
			break;
		}
	}

	nfc_run(s, cmd, extcmd, addrs, cnt, outbuf, inbuf ? sram : NULL);
	if (inbuf)
		memcpy(inbuf, sram, cnt);
	return 0;
}

static int sim_soft_waitrdy(struct nand_chip *nand,
			    const struct nand_subop *subop)
{
	return nand_soft_waitrdy(nand,
				 subop->instrs[0].ctx.waitrdy.timeout_ms);
}

/* verbatim from sunxi_nand.c */
static const struct nand_op_parser sunxi_nfc_op_parser = NAND_OP_PARSER(
	NAND_OP_PARSER_PATTERN(sim_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(true, 8),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(true),
			       NAND_OP_PARSER_PAT_DATA_IN_ELEM(true, 1024)),
	NAND_OP_PARSER_PATTERN(sim_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(true, 8),
			       NAND_OP_PARSER_PAT_DATA_OUT_ELEM(true, 1024),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(true)),
);

static const struct nand_op_parser sunxi_nfc_norb_op_parser = NAND_OP_PARSER(
	NAND_OP_PARSER_PATTERN(sim_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(true, 8),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_DATA_IN_ELEM(true, 1024)),
	NAND_OP_PARSER_PATTERN(sim_exec_subop,
			       NAND_OP_PARSER_PAT_CMD_ELEM(true),
			       NAND_OP_PARSER_PAT_ADDR_ELEM(true, 8),
			       NAND_OP_PARSER_PAT_DATA_OUT_ELEM(true, 1024),
			       NAND_OP_PARSER_PAT_CMD_ELEM(true)),
	NAND_OP_PARSER_PATTERN(sim_soft_waitrdy,
			       NAND_OP_PARSER_PAT_WAITRDY_ELEM(false)),
);

static int sim_exec_op(struct nand_chip *nand, const struct nand_operation *op,
		       bool check_only)
{
	struct sim *s = container_of(nand, struct sim, chip);

	if (!check_only) {	/* sunxi_nfc_select_chip() */
		s->nfc.ctl = SIM_NFC_CTL;
		s->nfc.timing_ctl = SIM_TIMING_CTL;
		s->nfc.timing_cfg = SIM_TIMING_CFG;
	}
	return nand_op_parser_exec_op(nand, norb ? &sunxi_nfc_norb_op_parser :
				      &sunxi_nfc_op_parser, op, check_only);
}

/* --- register model for ctnand_rr's polled path (simsunxi_nfc.h) -------- */

#define SIM_NFC_BUSY	(CTRR_NFC_CMD_FIFO_STATUS | CTRR_NFC_STA)

static void nfc_violation(struct sim_nfc *n, const char *what)
{
	n->violations++;
	strscpy(n->last_violation, what, sizeof(n->last_violation));
}

static struct sim_nfc *nfc_get(void)
{
	struct sim_nfc *n;

	if (!the_sim)
		return NULL;
	n = &the_sim->nfc;
	if (n->mid_page) {	/* what a stopped DMA page read leaves */
		n->mid_page = false;
		n->ctl |= CTRR_NFC_RAM_METHOD;
		n->ecc_ctl |= CTRR_NFC_ECC_EN | CTRR_NFC_RANDOM_EN | (8u << 12);
		n->inten = CTRR_NFC_CMD_INT_FLAG;
		n->st |= CTRR_NFC_CMD_INT_FLAG;
	}
	return n;
}

static void nfc_reset_done(struct sim_nfc *n)
{
	n->resets++;
	n->ctl = 0;
	n->timing_ctl = 0;
	n->timing_cfg = 0;
	n->ecc_ctl = 0;
	n->inten = 0;
	n->st = 0;
	n->stuck = false;
	n->busy_polls = 0;
	n->cmd_hangs = false;
}

static u32 nfc_rd32(void *ctx, unsigned int off)
{
	struct sim_nfc *n = nfc_get();
	u32 v;

	if (!n)
		return 0;
	switch (off) {
	case CTRR_NFC_CTL:
		if (n->reset_polls) {
			if (!--n->reset_polls)
				nfc_reset_done(n);
			return CTRR_NFC_RESET;
		}
		return n->ctl;
	case CTRR_NFC_ST:
		v = n->st;
		if (n->stuck || n->reset_polls) {
			v |= SIM_NFC_BUSY;
		} else if (n->busy_polls) {
			n->busy_polls--;
			v |= SIM_NFC_BUSY;
		} else if (n->cmd_hangs) {
			v |= CTRR_NFC_STA;
		}
		if (n->rb_busy_polls)
			n->rb_busy_polls--;
		else if (!n->rb_stuck)
			v |= CTRR_NFC_RB_STATE(0);
		return v;
	case CTRR_NFC_INT:
		return n->inten;
	case CTRR_NFC_TIMING_CTL:
		return n->timing_ctl;
	case CTRR_NFC_TIMING_CFG:
		return n->timing_cfg;
	case CTRR_NFC_ECC_CTL:
		return n->ecc_ctl;
	default:
		nfc_violation(n, "read of an unexpected register");
		return 0;
	}
}

static void nfc_cmd(struct sim *s, struct sim_nfc *n, u32 cmd)
{
	u32 addrs[2] = { n->addr_low, n->addr_high };
	u8 in[CTRR_PIO_MAX_DIN] = { 0 };
	u32 cnt = (cmd & CTRR_NFC_DATA_TRANS) ? n->cnt : 0;

	if (n->stuck || n->reset_polls || n->busy_polls || n->cmd_hangs)
		nfc_violation(n, "command while the controller is busy");
	if (n->ctl != SIM_NFC_CTL)
		nfc_violation(n, "command without the chip selected, or in DMA mode");
	if (n->ecc_ctl & (CTRR_NFC_ECC_EN | CTRR_NFC_RANDOM_EN))
		nfc_violation(n, "command with ECC or randomizer on");
	if (n->timing_ctl != SIM_TIMING_CTL || n->timing_cfg != SIM_TIMING_CFG)
		nfc_violation(n, "command with other timings than the driver's");
	if (n->inten)
		nfc_violation(n, "command with interrupts on");
	if ((cmd & CTRR_NFC_DATA_TRANS) &&
	    (!cnt || cnt > ((cmd & CTRR_NFC_ACCESS_DIR) ? 1u : CTRR_PIO_MAX_DIN)))
		nfc_violation(n, "transfer of an unexpected length");
	if ((cmd & CTRR_NFC_SEND_CMD2) && n->rcmd != HYNIX_RR_CMD_READSTART)
		nfc_violation(n, "second command is not 30h");
	n->cmds++;
	cnt = min_t(u32, cnt, CTRR_PIO_MAX_DIN);
	snfc_run(s->model, cmd, n->rcmd, addrs, cnt, n->ram0, in);
	if ((cmd & CTRR_NFC_DATA_TRANS) && !(cmd & CTRR_NFC_ACCESS_DIR))
		memcpy(n->ram0, in, cnt);
	if ((cmd & CTRR_NFC_WAIT_FLAG) && (n->rb_stuck || n->rb_busy_polls))
		n->cmd_hangs = true;	/* the controller waits for R/B */
	else
		n->st |= CTRR_NFC_CMD_INT_FLAG;
}

static void nfc_wr32(void *ctx, unsigned int off, u32 val)
{
	struct sim_nfc *n = nfc_get();

	if (!n)
		return;
	if (n->reset_polls && off != CTRR_NFC_ST)
		nfc_violation(n, "register written during a controller reset");
	switch (off) {
	case CTRR_NFC_CTL:
		if (val & CTRR_NFC_RESET) {
			n->reset_polls = 2;
			n->ctl = 0;
		} else {
			n->ctl = val;
		}
		break;
	case CTRR_NFC_ST:
		n->st &= ~(val & CTRR_NFC_INT_MASK);
		break;
	case CTRR_NFC_INT:
		n->inten = val;
		break;
	case CTRR_NFC_TIMING_CTL:
		n->timing_ctl = val;
		break;
	case CTRR_NFC_TIMING_CFG:
		n->timing_cfg = val;
		break;
	case CTRR_NFC_ADDR_LOW:
		n->addr_low = val;
		break;
	case CTRR_NFC_ADDR_HIGH:
		n->addr_high = val;
		break;
	case CTRR_NFC_RCMD_SET:
		n->rcmd = val;
		break;
	case CTRR_NFC_CNT:
		n->cnt = val;
		break;
	case CTRR_NFC_ECC_CTL:
		n->ecc_ctl = val;
		break;
	case CTRR_NFC_CMD:
		nfc_cmd(the_sim, n, val);
		break;
	default:
		nfc_violation(n, "write to an unexpected register");
	}
}

static u8 nfc_rd8(void *ctx, unsigned int off)
{
	struct sim_nfc *n = nfc_get();

	if (!n)
		return 0;
	if (off < CTRR_NFC_RAM0 || off >= CTRR_NFC_RAM0 + CTRR_PIO_MAX_DIN) {
		nfc_violation(n, "byte read outside RAM0");
		return 0;
	}
	return n->ram0[off - CTRR_NFC_RAM0];
}

static void nfc_wr8(void *ctx, unsigned int off, u8 val)
{
	struct sim_nfc *n = nfc_get();

	if (!n)
		return;
	if (off != CTRR_NFC_RAM0)
		nfc_violation(n, "byte write outside RAM0");
	n->ram0[0] = val;
}

static void nfc_delay_us(void *ctx, unsigned int us)
{
	udelay(us);
}

static const struct ctrr_pio_ops sim_nfc_ops = {
	.rd32 = nfc_rd32,
	.wr32 = nfc_wr32,
	.rd8 = nfc_rd8,
	.wr8 = nfc_wr8,
	.delay_us = nfc_delay_us,
};

static const struct simsunxi_nfc sim_nfc_pdata = {
	.ops = &sim_nfc_ops,
	.cs = 0,
	.rb = 0,
};

/* --- ECC engine ---------------------------------------------------------- */

static int sim_ecc_outcome(struct sim *s, int page, unsigned int steps)
{
	struct mtd_info *mtd = nand_to_mtd(&s->chip);
	int lvl = hm_level(s->model, &s->table);

	s->reads++;
	if (page == PAGE_IOERR && lvl == 1 && !s->ioerr_done) {
		s->ioerr_done = true;
		return -EIO;
	}
	if (lvl < 0 || !(page_mask(s, page) & (1u << lvl))) {
		mtd->ecc_stats.failed += steps;
		return 0;
	}
	mtd->ecc_stats.corrected += 2;
	return 2;
}

static int sim_read_page(struct nand_chip *nand, u8 *buf, int oob_required,
			 int page)
{
	struct sim *s = container_of(nand, struct sim, chip);
	struct mtd_info *mtd = nand_to_mtd(nand);
	int ret;

	ret = nand_read_page_op(nand, page, 0, buf, mtd->writesize);
	if (ret)
		return ret;
	if (oob_required)
		memset(nand->oob_poi, 0xff, mtd->oobsize);
	return sim_ecc_outcome(s, page, nand->ecc.steps);
}

static int sim_read_subpage(struct nand_chip *nand, u32 offs, u32 len,
			    u8 *buf, int page)
{
	struct sim *s = container_of(nand, struct sim, chip);
	int ret;

	ret = nand_read_page_op(nand, page, offs, buf + offs, len);
	if (ret)
		return ret;
	return sim_ecc_outcome(s, page, DIV_ROUND_UP(len, nand->ecc.size));
}

static int sim_read_oob(struct nand_chip *nand, int page)
{
	memset(nand->oob_poi, 0xff, nand_to_mtd(nand)->oobsize);
	return 0;
}

static int sim_write_page(struct nand_chip *nand, const u8 *buf,
			  int oob_required, int page)
{
	return -EROFS;
}

static int sim_write_oob(struct nand_chip *nand, int page)
{
	return -EROFS;
}

static int sim_ooblayout_ecc(struct mtd_info *mtd, int section,
			     struct mtd_oob_region *r)
{
	struct nand_chip *nand = mtd_to_nand(mtd);

	if (section)
		return -ERANGE;
	r->offset = 2;
	r->length = nand->ecc.total;
	return 0;
}

static int sim_ooblayout_free(struct mtd_info *mtd, int section,
			      struct mtd_oob_region *r)
{
	struct nand_chip *nand = mtd_to_nand(mtd);

	if (section)
		return -ERANGE;
	r->offset = 2 + nand->ecc.total;
	r->length = mtd->oobsize - r->offset;
	return 0;
}

static const struct mtd_ooblayout_ops sim_ooblayout = {
	.ecc = sim_ooblayout_ecc,
	.free = sim_ooblayout_free,
};

static int sim_attach_chip(struct nand_chip *nand)
{
	struct nand_ecc_ctrl *ecc = &nand->ecc;

	ecc->engine_type = NAND_ECC_ENGINE_TYPE_ON_HOST;
	ecc->size = 1024;
	ecc->strength = 40;
	ecc->bytes = 70;
	ecc->read_page = sim_read_page;
	ecc->read_subpage = sim_read_subpage;
	ecc->write_page = sim_write_page;
	ecc->read_oob = sim_read_oob;
	ecc->write_oob = sim_write_oob;
	mtd_set_ooblayout(nand_to_mtd(nand), &sim_ooblayout);
	nand->options |= NAND_SUBPAGE_READ | NAND_NO_BBM_QUIRK | NAND_SKIP_BBTSCAN;
	if (noscramble)
		nand->options &= ~NAND_NEED_SCRAMBLING;
	return 0;
}

static const struct nand_controller_ops sim_ctrl_ops = {
	.attach_chip = sim_attach_chip,
	.exec_op = sim_exec_op,
};

/* --- debugfs ------------------------------------------------------------- */

static int level_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", hm_level(the_sim->model, &the_sim->table));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(level);

static int last_violation_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s\n", the_sim->model->last_violation);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(last_violation);

static int table_show(struct seq_file *m, void *v)
{
	unsigned int l;

	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		seq_printf(m, "level %u  %*ph\n", l, HYNIX_RR_REGS,
			   the_sim->table.val[l]);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(table);

/*
 * The wire trace. Reading it also marks the position, so that the reboot
 * notifier can print what was sent after the last read.
 */
static int trace_show(struct seq_file *m, void *v)
{
	const struct hm_chip *c = the_sim->model;
	char line[HM_CYCLE_STR_MAX];
	unsigned int i;

	for (i = 0; i < c->ncycles && i < HM_LOG_MAX; i++) {
		hm_cycle_str(&c->log[i], line, sizeof(line));
		seq_printf(m, "%s\n", line);
	}
	if (c->ncycles > HM_LOG_MAX)
		seq_printf(m, "TRUNCATED at %u of %u cycles\n", HM_LOG_MAX,
			   c->ncycles);
	the_sim->trace_mark = c->ncycles;
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(trace);

/* --- reboot, restart, panic: report the chip state after ctnand_rr ------ */

static void sim_report(const char *when)
{
	const struct hm_chip *c;
	const struct sim_nfc *n;
	char line[HM_CYCLE_STR_MAX];
	unsigned int i;

	if (!the_sim)
		return;
	c = the_sim->model;
	n = &the_sim->nfc;
	for (i = the_sim->trace_mark; i < c->ncycles && i < HM_LOG_MAX; i++) {
		hm_cycle_str(&c->log[i], line, sizeof(line));
		pr_info("at %s: cycle %s\n", when, line);
	}
	the_sim->trace_mark = c->ncycles;
	pr_info("at %s: level %d, violations %u, program/erase %u\n", when,
		hm_level(c, &the_sim->table), c->violations, c->program_erase);
	pr_info("at %s: controller commands %u, resets %u, violations %u%s%s\n",
		when, n->cmds, n->resets, n->violations,
		n->violations ? ": " : "", n->last_violation);
}

static int sim_reboot(struct notifier_block *nb, unsigned long a, void *d)
{
	sim_report("reboot");
	return NOTIFY_DONE;
}

static struct notifier_block sim_reboot_nb = {
	.notifier_call = sim_reboot,
	.priority = 0,		/* after ctnand_rr (priority 1) */
};

static int sim_restart(struct notifier_block *nb, unsigned long a, void *d)
{
	sim_report("restart");
	return NOTIFY_DONE;
}

static struct notifier_block sim_restart_nb = {
	.notifier_call = sim_restart,
	.priority = 254,	/* after ctnand_rr (255), before the reset (PSCI 129) */
};

static int sim_panic(struct notifier_block *nb, unsigned long a, void *d)
{
	sim_report("panic");
	return NOTIFY_DONE;
}

static struct notifier_block sim_panic_nb = {
	.notifier_call = sim_panic,
	.priority = 254,	/* after ctnand_rr (255) */
};

/* hold_chip_lock: a thread takes chip->lock and keeps it, as a CPU stopped
 * in the middle of a retry sequence would */
static int sim_holder_fn(void *data)
{
	struct sim *s = data;

	mutex_lock(&s->chip.lock);
	pr_info("holding chip->lock\n");
	while (!kthread_should_stop())
		msleep(50);
	mutex_unlock(&s->chip.lock);
	return 0;
}

static ssize_t hold_chip_lock_write(struct file *f, const char __user *ubuf,
				    size_t len, loff_t *ppos)
{
	struct sim *s = the_sim;

	if (!s || s->holder)
		return -EBUSY;
	s->holder = kthread_run(sim_holder_fn, s, "simsunxi-hold");
	if (IS_ERR(s->holder)) {
		s->holder = NULL;
		return -ENOMEM;
	}
	msleep(100);	/* until it holds the lock */
	return len;
}

static const struct file_operations hold_chip_lock_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = hold_chip_lock_write,
	.llseek = noop_llseek,
};

static int nfc_last_violation_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s\n", the_sim->nfc.last_violation);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nfc_last_violation);

/* --- platform driver ----------------------------------------------------- */

static struct mtd_partition sim_parts[] = {
	{ .name = "spl", .offset = 0, .size = SZ_8M },
	{ .name = "uboot", .offset = SZ_8M, .size = SZ_8M },
	{ .name = "rootfs", .offset = SZ_16M, .size = MTDPART_SIZ_FULL },
};

static void sim_make_otp(struct sim *s)
{
	u8 *raw = s->model->otp;
	unsigned int j;

	hm_example_table(&s->table, 0x30);
	hm_make_otp(raw, &s->table);
	if (!strcmp(otp, "onebad")) {
		raw[2 + 9] ^= 0x01;
	} else if (!strcmp(otp, "allbad")) {
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			raw[2 + j * HYNIX_RR_COPY_BYTES + 64 + j] ^= 0x40;
	} else if (!strcmp(otp, "header")) {
		raw[0] = 0x07;
	} else if (!strcmp(otp, "flat")) {
		struct hynix_rr_table flat = s->table;

		for (j = 1; j < HYNIX_RR_LEVELS; j++)
			memcpy(flat.val[j], flat.val[0], HYNIX_RR_REGS);
		hm_make_otp(raw, &flat);
	} else if (!strcmp(otp, "differ")) {
		raw[2 + 3 * HYNIX_RR_COPY_BYTES + 10] ^= 0x01;
		raw[2 + 3 * HYNIX_RR_COPY_BYTES + 64 + 10] ^= 0x01;
	} else if (!strcmp(otp, "transient")) {
		s->corrupt_transfers = 2;	/* first two OTP reads bad */
	}
}

/*
 * Negative control for SPEC §9: one operation that has a command after
 * address and data, but none before. sunxi_nfc_exec_subop() puts that
 * command into CMD1, so the chip sees 16h before the address.
 */
static void sim_trapdemo(struct sim *s)
{
	static const u8 addr = 0xcc, data = 0x4d;
	struct nand_op_instr instrs[] = {
		NAND_OP_ADDR(1, &addr, 0),
		NAND_OP_8BIT_DATA_OUT(1, &data, 0),
		NAND_OP_CMD(0x16, 0),
	};
	struct nand_operation op = NAND_OPERATION(0, instrs);
	struct hm_chip *m = s->model;
	unsigned int first = m->ncycles, i;

	nand_select_target(&s->chip, 0);
	sim_exec_op(&s->chip, &op, false);
	nand_deselect_target(&s->chip);
	for (i = first; i < m->ncycles && i < HM_LOG_MAX; i++)
		pr_info("trapdemo: cycle %u type %u byte %02x\n", i - first,
			m->log[i].type, m->log[i].byte);
	pr_info("trapdemo: first cycle is %s %02xh; violations %u (%s)\n",
		m->log[first].type == HYNIX_RR_CY_CMD ? "CMD" : "not CMD",
		m->log[first].byte, m->violations, m->last_violation);
	m->violations = 0;
	m->last_violation[0] = 0;
	m->st = HM_IDLE;
}

static int sim_probe(struct platform_device *pdev)
{
	static const u8 good_id[8] = { 0xad, 0xde, 0x94, 0xda, 0x74, 0xc4, 0xad, 0xde };
	static const u8 etr_id[8] = { 0xad, 0xde, 0x14, 0xa7, 0x42, 0x4a, 0xad, 0xde };
	struct mtd_info *mtd;
	struct sim *s;
	u8 *tmp;
	int ret;

	s = devm_kzalloc(&pdev->dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->model = devm_kzalloc(&pdev->dev, sizeof(*s->model), GFP_KERNEL);
	tmp = devm_kzalloc(&pdev->dev, HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES,
			   GFP_KERNEL);
	if (!s->model || !tmp)
		return -ENOMEM;

	hm_example_table(&s->table, 0x30);
	hm_make_otp(tmp, &s->table);
	hm_init(s->model, tmp, s->table.val[0]);
	s->model->allow_generic = true;
	memcpy(s->model->id, wrongid ? etr_id : good_id, 8);
	sim_make_otp(s);

	nand_controller_init(&s->ctrl);
	s->ctrl.ops = &sim_ctrl_ops;
	s->chip.controller = &s->ctrl;
	mtd = nand_to_mtd(&s->chip);
	mtd->dev.parent = &pdev->dev;
	mtd->owner = THIS_MODULE;
	mtd->name = "simsunxi.0";

	ret = nand_scan(&s->chip, 1);
	if (ret)
		return ret;
	ret = mtd_device_register(mtd, sim_parts, ARRAY_SIZE(sim_parts));
	if (ret) {
		nand_cleanup(&s->chip);
		return ret;
	}
	platform_set_drvdata(pdev, s);
	the_sim = s;
	if (trapdemo)
		sim_trapdemo(s);

	s->dbg = debugfs_create_dir(KBUILD_MODNAME, NULL);
	debugfs_create_file("level", 0444, s->dbg, NULL, &level_fops);
	debugfs_create_file("last_violation", 0444, s->dbg, NULL,
			    &last_violation_fops);
	debugfs_create_file("table", 0444, s->dbg, NULL, &table_fops);
	debugfs_create_file("trace", 0444, s->dbg, NULL, &trace_fops);
	debugfs_create_u32("violations", 0444, s->dbg, &s->model->violations);
	debugfs_create_u32("program_erase", 0444, s->dbg, &s->model->program_erase);
	debugfs_create_u32("otp_reads", 0444, s->dbg, &s->model->otp_reads);
	debugfs_create_u32("otp_exits", 0444, s->dbg, &s->model->otp_exits);
	debugfs_create_u32("commits", 0444, s->dbg, &s->model->commits);
	debugfs_create_u32("cycles", 0444, s->dbg, &s->model->ncycles);
	debugfs_create_u32("reads", 0444, s->dbg, &s->reads);
	debugfs_create_bool("nfc_mid_page", 0644, s->dbg, &s->nfc.mid_page);
	debugfs_create_bool("nfc_stuck", 0644, s->dbg, &s->nfc.stuck);
	debugfs_create_u32("nfc_busy_polls", 0644, s->dbg, &s->nfc.busy_polls);
	debugfs_create_u32("nfc_rb_busy_polls", 0644, s->dbg, &s->nfc.rb_busy_polls);
	debugfs_create_bool("nfc_rb_stuck", 0644, s->dbg, &s->nfc.rb_stuck);
	debugfs_create_u32("nfc_cmds", 0444, s->dbg, &s->nfc.cmds);
	debugfs_create_u32("nfc_resets", 0444, s->dbg, &s->nfc.resets);
	debugfs_create_u32("nfc_violations", 0444, s->dbg, &s->nfc.violations);
	debugfs_create_file("nfc_last_violation", 0444, s->dbg, NULL,
			    &nfc_last_violation_fops);
	debugfs_create_file("hold_chip_lock", 0200, s->dbg, NULL,
			    &hold_chip_lock_fops);
	pr_info("ready: otp=%s norb=%d wrongid=%d noscramble=%d\n", otp, norb,
		wrongid, noscramble);
	return 0;
}

static void sim_remove(struct platform_device *pdev)
{
	struct sim *s = platform_get_drvdata(pdev);

	debugfs_remove_recursive(s->dbg);
	if (s->holder)
		kthread_stop(s->holder);
	WARN_ON(mtd_device_unregister(nand_to_mtd(&s->chip)));
	nand_cleanup(&s->chip);
	the_sim = NULL;
}

static struct platform_driver sim_driver = {
	.probe = sim_probe,
	.remove_new = sim_remove,
	.driver = {
		.name = "sunxi_nand",	/* what ctnand_rr checks */
	},
};

static int __init sim_init(void)
{
	int ret;

	ret = platform_driver_register(&sim_driver);
	if (ret)
		return ret;
	/* the platform data is only read by ctnand_rr's QEMU test build */
	sim_pdev = platform_device_register_data(NULL, "sunxi_nand", -1,
						 &sim_nfc_pdata,
						 sizeof(sim_nfc_pdata));
	if (IS_ERR(sim_pdev)) {
		platform_driver_unregister(&sim_driver);
		return PTR_ERR(sim_pdev);
	}
	register_reboot_notifier(&sim_reboot_nb);
	register_restart_handler(&sim_restart_nb);
	atomic_notifier_chain_register(&panic_notifier_list, &sim_panic_nb);
	return 0;
}

static void __exit sim_exit(void)
{
	atomic_notifier_chain_unregister(&panic_notifier_list, &sim_panic_nb);
	unregister_restart_handler(&sim_restart_nb);
	unregister_reboot_notifier(&sim_reboot_nb);
	platform_device_unregister(sim_pdev);
	platform_driver_unregister(&sim_driver);
}

module_init(sim_init);
module_exit(sim_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TEST ONLY: simulated sunxi NAND controller with a Hynix H27UCG8T2ATR bus model");
