// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The emergency restore (ctrr_pio.c, SPEC §5.3) on a register model of the
 * A10/A20 NAND controller (nfc_emu.c) in front of the Hynix bus model:
 *
 *  1. encoding: each operation as an NFC command word puts exactly the bus
 *     cycles of hynix_rr_op_cycles() on the bus (the same NFC model the
 *     QEMU test uses behind sunxi_nand's own encoder);
 *  2. a clean restore: the cycles, level 0, the 37h read-back;
 *  3. faults: controller busy, stuck (reset), DMA state left behind, chip
 *     busy, R/B stuck, commands that never complete, slow commands, any
 *     budget; random combinations. The total time never exceeds the budget;
 *  4. cut points: a retry workload driven like ctnand_rr_main.c does it
 *     (level marked unknown before an operation that can change a
 *     register, the tracked level after each call), stopped at every bus
 *     operation and inside it, as a stopped CPU would leave it. The tracked
 *     level 0 must mean the chip is at level 0; for anything else the
 *     emergency restore must bring it there.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ctrr_pio.h"
#include "hynix_model.h"
#include "nfc_emu.h"
#include "sunxi_nfc_model.h"
#include "testutil.h"

#define CS	0
#define RB	0

static unsigned int rnd_state = 12345;

static unsigned int rnd(unsigned int n)
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return n ? (rnd_state >> 8) % n : 0;
}

struct bench {
	struct hm_chip chip;
	struct hynix_rr_table t;
	struct nfc_emu emu;
	struct ctrr_pio_cfg cfg;
	struct ctrr_pio pio;
	struct ctrr_emerg_report rep;
};

static int model_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	return hm_exec_op(ctx, op, buf);
}

static void bench_init(struct bench *b, u8 seed, int level)
{
	u8 otp[HYNIX_RR_RAW_BYTES];
	struct hynix_rr_io io = { .exec = model_exec, .ctx = &b->chip };

	memset(b, 0, sizeof(*b));
	hm_example_table(&b->t, seed);
	hm_make_otp(otp, &b->t);
	hm_init(&b->chip, otp, b->t.val[0]);
	if (level > 0)
		hynix_rr_write_level(&io, &b->t, level);
	nfc_emu_init(&b->emu, &b->chip, CS, RB, &b->cfg);
}

static int bench_run(struct bench *b, int level, unsigned int budget)
{
	ctrr_pio_init(&b->pio, &nfc_emu_ops, &b->emu, &b->cfg, budget);
	return ctrr_emergency_restore(&b->pio, &b->t, level, &b->rep);
}

/* --- 1. encoding ------------------------------------------------------------ */

static void test_encode(void)
{
	static const struct hynix_rr_op ops[] = {
		{ .type = HYNIX_RR_OP_RESET, .cmd = HYNIX_RR_CMD_RESET },
		{ .type = HYNIX_RR_OP_CMD, .cmd = HYNIX_RR_CMD_APPLY },
		{ .type = HYNIX_RR_OP_CMD_WAIT, .cmd = HYNIX_RR_CMD_OTP_EXIT },
		{ .type = HYNIX_RR_OP_CMD_ADDR_DOUT, .cmd = HYNIX_RR_CMD_SET_PARAM,
		  .addr = 0xcc, .data = 0x5a },
		{ .type = HYNIX_RR_OP_CMD_ADDR_DOUT, .cmd = HYNIX_RR_CMD_SET_PARAM,
		  .addr = 0xaf, .data = 0x00 },
		{ .type = HYNIX_RR_OP_CMD_ADDR_DIN, .cmd = HYNIX_RR_CMD_GET_PARAM,
		  .addr = 0xbf, .len = 1 },
		{ .type = HYNIX_RR_OP_READ_PAGE, .page = HYNIX_RR_OTP_PAGE, .len = 2 },
		{ .type = HYNIX_RR_OP_READ_PAGE, .page = 0x12345, .len = 1 },
	};
	static const struct hynix_rr_op unsupported[] = {
		{ .type = HYNIX_RR_OP_ADDR, .addr = 0xcc },
		{ .type = HYNIX_RR_OP_DOUT, .data = 0x4d },
		{ .type = HYNIX_RR_OP_DIN, .len = HYNIX_RR_OTP_BYTES },
		{ .type = 0x7f },
	};
	struct hynix_rr_op din2 = ops[5];
	unsigned int i, k;

	/* two transcriptions of sunxi_nand.c's bits must agree */
	CHECK(CTRR_NFC_SEND_ADR == SNFC_SEND_ADR &&
	      CTRR_NFC_ACCESS_DIR == SNFC_ACCESS_DIR &&
	      CTRR_NFC_DATA_TRANS == SNFC_DATA_TRANS &&
	      CTRR_NFC_SEND_CMD1 == SNFC_SEND_CMD1 &&
	      CTRR_NFC_WAIT_FLAG == SNFC_WAIT_FLAG &&
	      CTRR_NFC_DATA_SWAP_METHOD == SNFC_DATA_SWAP_METHOD &&
	      CTRR_NFC_SEND_CMD2 == SNFC_SEND_CMD2 &&
	      CTRR_NFC_ADR_NUM(1) == SNFC_ADR_NUM(1) &&
	      CTRR_NFC_ADR_NUM(5) == SNFC_ADR_NUM(5),
	      "NFC command bits equal sunxi_nfc_model.h");

	for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		struct hynix_rr_cycle want[HYNIX_RR_MAX_OP_CYCLES];
		struct ctrr_nfc_cmd c;
		struct hm_chip m;
		u8 in[CTRR_PIO_MAX_DIN] = { 0 };
		u32 cmd;
		int n;

		memset(&m, 0, sizeof(m));
		m.allow_generic = true;
		CHECK(ctrr_pio_encode(&ops[i], &c) == 0, "op %u encodes", i);
		cmd = c.cmd;
		snfc_run(&m, c.cmd, c.rcmd, c.addr,
			 (c.cmd & CTRR_NFC_DATA_TRANS) ? c.cnt : 0, &c.data, in);
		n = hynix_rr_op_cycles(&ops[i], want, HYNIX_RR_MAX_OP_CYCLES);
		CHECK(n > 0 && (unsigned int)n == m.ncycles,
		      "op %u: %u cycles on the bus, want %d", i, m.ncycles, n);
		for (k = 0; k < m.ncycles && (int)k < n; k++)
			CHECK(m.log[k].type == want[k].type &&
			      m.log[k].byte == want[k].byte &&
			      m.log[k].len == want[k].len,
			      "op %u cycle %u: %u/%02x/%u, want %u/%02x/%u", i, k,
			      m.log[k].type, m.log[k].byte, m.log[k].len,
			      want[k].type, want[k].byte, want[k].len);
		CHECK(!(cmd & 0xc0000000u) &&
		      !!(cmd & SNFC_SEND_CMD2) == (ops[i].type == HYNIX_RR_OP_READ_PAGE),
		      "op %u: a normal command, CMD2 only for the read", i);
	}
	for (i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); i++) {
		struct ctrr_nfc_cmd c;

		CHECK(ctrr_pio_encode(&unsupported[i], &c) == -EOPNOTSUPP,
		      "op type %u not sent by the polled path", unsupported[i].type);
	}
	{
		struct hynix_rr_op rd3 = ops[6];
		struct ctrr_nfc_cmd c;

		din2.len = 2;
		CHECK(ctrr_pio_encode(&din2, &c) == -EINVAL, "37h with 2 bytes refused");
		rd3.len = 3;
		CHECK(ctrr_pio_encode(&rd3, &c) == -EINVAL, "page read of 3 bytes refused");
	}

	/* bind-time check of the controller set-up */
	{
		struct ctrr_pio_cfg c = { .rb = 0 };

		c.ctl = CTRR_NFC_EN | CTRR_NFC_CE_SEL(0) | (3u << 8);
		CHECK(ctrr_pio_check_cfg(&c, 0) == 0, "cfg cs 0 rb 0");
		CHECK(ctrr_pio_check_cfg(&c, 1) == -EINVAL, "cfg other cs");
		c.rb = 1;
		CHECK(ctrr_pio_check_cfg(&c, 0) == -EINVAL, "cfg other rb");
		c.ctl |= CTRR_NFC_RB_SEL(1);
		CHECK(ctrr_pio_check_cfg(&c, 0) == 0, "cfg rb 1");
		c.rb = 2;
		CHECK(ctrr_pio_check_cfg(&c, 0) == -EINVAL, "cfg rb 2");
		c.rb = 1;
		c.ctl &= ~CTRR_NFC_EN;
		CHECK(ctrr_pio_check_cfg(&c, 0) == -EINVAL, "cfg not enabled");
		c.ctl |= CTRR_NFC_EN | CTRR_NFC_RAM_METHOD;
		CHECK(ctrr_pio_check_cfg(&c, 0) == -EINVAL, "cfg in DMA mode");
	}

	/* what can change the registers */
	for (i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
		CHECK(ctrr_op_may_change_regs(&ops[i]) ==
		      (ops[i].type != HYNIX_RR_OP_RESET &&
		       ops[i].type != HYNIX_RR_OP_CMD_ADDR_DIN),
		      "op %u: may change registers", i);
	for (i = 0; i < hynix_rr_otp_entry_nops; i++)
		CHECK(ctrr_op_may_change_regs(&hynix_rr_otp_entry_ops[i]) ==
		      (hynix_rr_otp_entry_ops[i].type != HYNIX_RR_OP_RESET),
		      "OTP entry op %u", i);
}

/* --- 2. a clean restore -------------------------------------------------- */

static void expect_restore_cycles(const struct bench *b, unsigned int from,
				  const char *what)
{
	struct hynix_rr_op ops[HYNIX_RR_SET_LEVEL_OPS + HYNIX_RR_GET_REGS_OPS + 2];
	struct hynix_rr_cycle cy[HYNIX_RR_MAX_OP_CYCLES];
	unsigned int n = 0, i, pos = from;
	int k, nc;

	ops[n++] = hynix_rr_reset_op;
	n += hynix_rr_build_set_level(&b->t, 0, ops + n);
	/* one page read before the read-back (row 0x200, 2 bytes) */
	ops[n++] = (struct hynix_rr_op){ .type = HYNIX_RR_OP_READ_PAGE,
					 .page = HYNIX_RR_OTP_PAGE,
					 .len = HYNIX_RR_HDR_BYTES };
	n += hynix_rr_build_get_regs(ops + n);
	for (i = 0; i < n; i++) {
		nc = hynix_rr_op_cycles(&ops[i], cy, HYNIX_RR_MAX_OP_CYCLES);
		for (k = 0; k < nc; k++, pos++) {
			const struct hynix_rr_cycle *c = &b->chip.log[pos];

			if (pos >= b->chip.ncycles) {
				CHECK(0, "%s: trace ends at op %u", what, i);
				return;
			}
			CHECK(c->type == cy[k].type && c->byte == cy[k].byte &&
			      c->len == cy[k].len, "%s: op %u cycle %d", what, i, k);
		}
	}
	CHECK(pos == b->chip.ncycles, "%s: %u cycles, want %u", what,
	      b->chip.ncycles - from, pos - from);
}

static void check_restored(struct bench *b, int ret, const char *what)
{
	CHECK(ret == 0, "%s: restore ok (%d, %s)", what, ret,
	      b->rep.failed ? b->rep.failed : "-");
	CHECK(hm_level(&b->chip, &b->t) == 0, "%s: chip at level 0", what);
	CHECK(b->rep.readback_ret == 0 && b->rep.readback_ok,
	      "%s: read-back is level 0", what);
	CHECK(!memcmp(b->rep.regs, b->t.val[0], HYNIX_RR_REGS),
	      "%s: read-back bytes", what);
	CHECK(b->emu.violations == 0, "%s: controller used correctly (%s)", what,
	      b->emu.last_violation);
	CHECK(b->chip.violations == 0, "%s: no protocol violation (%s)", what,
	      b->chip.last_violation);
	CHECK(b->chip.program_erase == 0, "%s: no program/erase", what);
	CHECK(b->emu.now <= CTRR_PIO_BUDGET_US, "%s: %llu us", what, b->emu.now);
	CHECK(b->rep.spent_us == b->emu.now,
	      "%s: every access charged (%u us charged, %llu us taken)", what,
	      b->rep.spent_us, b->emu.now);
}

static void test_clean(void)
{
	struct bench b;
	unsigned int c0;
	int ret, l;

	for (l = 1; l < HYNIX_RR_LEVELS; l++) {
		bench_init(&b, 0x30 + l, l);
		CHECK(hm_level(&b.chip, &b.t) == l, "at level %d before", l);
		c0 = b.chip.ncycles;
		ret = bench_run(&b, l, CTRR_PIO_BUDGET_US);
		check_restored(&b, ret, "clean");
		expect_restore_cycles(&b, c0, "clean");
		CHECK(!b.rep.nfc_busy && !b.rep.nfc_reset && !b.rep.chip_busy,
		      "clean: nothing found busy");
		CHECK(b.emu.now < 1000, "clean: fast (%llu us)", b.emu.now);
		CHECK(b.emu.cmds == 1 + 16 + 1 + 8, "clean: 26 commands (%u)",
		      b.emu.cmds);
	}

	/*
	 * A chip that reports with 37h the values of the last array read
	 * (board #1, BENCH-TEST.md section 7): left at level 5 after a read
	 * at level 5, the read-back must still show level 0, because the
	 * restore reads a page before it.
	 */
	bench_init(&b, 0x4f, 5);
	b.chip.latch_on_read = true;
	{
		const struct hynix_rr_op rd = { .type = HYNIX_RR_OP_READ_PAGE,
						.page = 0x1234, .len = 2 };
		u8 two[2], regs[HYNIX_RR_REGS];

		hm_exec_op(&b.chip, &rd, two);	/* the read at level 5 */
		hynix_rr_write_level(&(struct hynix_rr_io){ model_exec, &b.chip },
				     &b.t, 0);
		hynix_rr_read_regs(&(struct hynix_rr_io){ model_exec, &b.chip }, regs);
		CHECK(!memcmp(regs, b.t.val[5], HYNIX_RR_REGS),
		      "latch model: 37h after a write without a read shows the old level");
		hynix_rr_write_level(&(struct hynix_rr_io){ model_exec, &b.chip },
				     &b.t, 5);
	}
	ret = bench_run(&b, 5, CTRR_PIO_BUDGET_US);
	check_restored(&b, ret, "37h shows the last read's values");

	/* level unknown (a write failed half-way): restored as well */
	bench_init(&b, 0x50, 6);
	ret = bench_run(&b, HYNIX_RR_LEVEL_UNKNOWN, CTRR_PIO_BUDGET_US);
	check_restored(&b, ret, "unknown level");

	/* level 0: not a single register access */
	bench_init(&b, 0x51, 0);
	ret = bench_run(&b, 0, CTRR_PIO_BUDGET_US);
	CHECK(ret == 0 && b.emu.accesses == 0 && b.chip.ncycles == 0,
	      "level 0: nothing touched (%d, %u accesses)", ret, b.emu.accesses);
	CHECK(b.rep.readback_ret == -EAGAIN, "level 0: no read-back");
}

/* --- 3. faults ---------------------------------------------------------------- */

struct fault {
	const char *name;
	void (*set)(struct nfc_emu *e);
	bool ok;		/* level 0 reached */
	bool nfc_reset;		/* controller reset expected */
	bool chip_busy;
	bool chip_stuck;
	unsigned int min_us;	/* at least this long */
};

static void f_mid_page(struct nfc_emu *e) { nfc_emu_mid_page_op(e); }
static void f_busy3ms(struct nfc_emu *e) { e->busy_until = 3000; }
static void f_cmd_running(struct nfc_emu *e)
{
	nfc_emu_mid_page_op(e);
	e->cmd_running = true;		/* a page operation of a stopped CPU */
	e->cmd_done_at = 4000;
}
static void f_stuck(struct nfc_emu *e) { nfc_emu_mid_page_op(e); e->stuck = true; }
static void f_reset_stuck(struct nfc_emu *e) { e->stuck = true; e->reset_stuck = true; }
static void f_chip2ms(struct nfc_emu *e) { e->chip_ready_at = 2000; }
static void f_chip12ms(struct nfc_emu *e) { e->chip_ready_at = 12000; }
static void f_chip40ms(struct nfc_emu *e) { e->chip_ready_at = 40000; }
static void f_rb_stuck(struct nfc_emu *e) { e->rb_stuck = true; }
static void f_no_int(struct nfc_emu *e) { e->no_int = true; }
static void f_slow(struct nfc_emu *e) { e->cmd_us = 900; }
static void f_slower(struct nfc_emu *e) { e->cmd_us = 3000; }
static void f_everything(struct nfc_emu *e)
{
	nfc_emu_mid_page_op(e);
	e->stuck = true;
	e->chip_ready_at = 30000;	/* busy past the controller reset */
	e->cmd_us = 100;
}

static const struct fault faults[] = {
	{ "DMA page op left behind", f_mid_page, true, false, false, false, 0 },
	{ "controller busy 3 ms", f_busy3ms, true, false, false, false, 3000 },
	{ "page op of a stopped CPU running", f_cmd_running, true, false, false, false, 4000 },
	{ "controller stuck", f_stuck, true, true, false, false, CTRR_PIO_IDLE_US },
	{ "controller reset never ends", f_reset_stuck, false, true, false, false, CTRR_PIO_IDLE_US },
	{ "chip busy 2 ms", f_chip2ms, true, false, true, false, 2000 },
	{ "chip busy 12 ms", f_chip12ms, true, false, true, false, 12000 },
	{ "chip busy 40 ms", f_chip40ms, true, false, true, true, CTRR_PIO_READY_US },
	{ "R/B stuck low", f_rb_stuck, false, false, true, true, CTRR_PIO_READY_US },
	{ "commands never complete", f_no_int, false, false, false, false, 0 },
	{ "commands take 0.9 ms", f_slow, true, false, false, false, 26 * 900 },
	{ "commands take 3 ms", f_slower, false, false, false, false, 0 },
	{ "stuck, chip busy, slow", f_everything, true, true, true, false, CTRR_PIO_IDLE_US },
};

static void test_faults(void)
{
	struct bench b;
	unsigned int i;
	int ret;

	for (i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
		const struct fault *f = &faults[i];

		bench_init(&b, 0x60 + i, 4);
		f->set(&b.emu);
		ret = bench_run(&b, 4, CTRR_PIO_BUDGET_US);
		printf("  %-34s ret %4d  %5llu us  %s%s%s%s%s\n", f->name, ret,
		       b.emu.now, b.rep.nfc_busy ? "nfc-busy " : "",
		       b.rep.nfc_reset ? "nfc-reset " : "",
		       b.rep.chip_busy ? "chip-busy " : "",
		       b.rep.chip_stuck ? "chip-stuck " : "",
		       b.rep.failed ? b.rep.failed : "");
		if (f->ok) {
			check_restored(&b, ret, f->name);
		} else {
			CHECK(ret != 0 && b.rep.failed, "%s: fails (%d)", f->name, ret);
			CHECK(b.emu.violations == 0, "%s: controller used correctly (%s)",
			      f->name, b.emu.last_violation);
			CHECK(b.chip.program_erase == 0, "%s: no program/erase", f->name);
		}
		CHECK(b.emu.now <= CTRR_PIO_BUDGET_US, "%s: within the budget (%llu us)",
		      f->name, b.emu.now);
		CHECK(b.rep.spent_us == b.emu.now, "%s: every access charged",
		      f->name);
		CHECK(b.emu.now >= f->min_us, "%s: waited at least %u us (%llu)",
		      f->name, f->min_us, b.emu.now);
		CHECK(b.rep.nfc_reset == f->nfc_reset, "%s: controller reset %d",
		      f->name, b.rep.nfc_reset);
		CHECK(b.rep.chip_busy == f->chip_busy && b.rep.chip_stuck == f->chip_stuck,
		      "%s: chip busy %d stuck %d", f->name, b.rep.chip_busy,
		      b.rep.chip_stuck);
		/* FFh never aborts what the chip is doing within the wait */
		CHECK(b.emu.resets_while_chip_busy == (f->chip_stuck ? 1u : 0u),
		      "%s: FFh while the chip is busy: %u", f->name,
		      b.emu.resets_while_chip_busy);
		if (f->nfc_reset && f->ok)
			CHECK(b.emu.resets == 1, "%s: one controller reset", f->name);
	}
}

/* every budget from 0 to the full one, on a stuck controller and a busy chip */
static void test_budgets(void)
{
	struct bench b;
	unsigned int budget, over = 0, okcount = 0;
	int ret;

	for (budget = 0; budget <= CTRR_PIO_BUDGET_US; budget += budget < 64 ? 1 : 97) {
		bench_init(&b, 0x70, 3);
		b.emu.stuck = true;
		b.emu.chip_ready_at = 5000;
		ret = bench_run(&b, 3, budget);
		if (b.emu.now > budget)
			over++;
		CHECK(b.rep.spent_us == b.emu.now, "budget %u: every access charged",
		      budget);
		if (!ret)
			okcount++;
		CHECK(b.emu.violations == 0, "budget %u: controller used correctly (%s)",
		      budget, b.emu.last_violation);
		CHECK(ret || hm_level(&b.chip, &b.t) == 0, "budget %u: ok means level 0",
		      budget);
	}
	CHECK(over == 0, "no run took longer than its budget (%u did)", over);
	CHECK(okcount > 0, "large budgets succeed (%u)", okcount);
}

/* random fault combinations */
static void test_random(void)
{
	unsigned int i, ok = 0, failed = 0, resets = 0, no_readback = 0;
	struct bench b;
	int ret, lvl;

	for (i = 0; i < 4000; i++) {
		lvl = 1 + rnd(7);
		bench_init(&b, (u8)rnd(256), lvl);
		if (rnd(3) == 0)
			nfc_emu_mid_page_op(&b.emu);
		if (rnd(4) == 0)
			b.emu.busy_until = rnd(40000);
		if (rnd(8) == 0) {
			b.emu.cmd_running = true;
			b.emu.cmd_done_at = rnd(30000);
		}
		b.emu.stuck = rnd(10) == 0;
		b.emu.reset_stuck = rnd(50) == 0;
		if (rnd(4) == 0)
			b.emu.chip_ready_at = rnd(50000);
		b.emu.rb_stuck = rnd(60) == 0;
		b.emu.no_int = rnd(60) == 0;
		b.emu.cmd_us = 1 + (rnd(5) == 0 ? rnd(3000) : rnd(20));
		b.emu.reset_us = 1 + rnd(rnd(10) == 0 ? 3000 : 20);
		ret = bench_run(&b, rnd(5) ? lvl : HYNIX_RR_LEVEL_UNKNOWN,
				CTRR_PIO_BUDGET_US);
		CHECK(b.emu.now <= CTRR_PIO_BUDGET_US, "random %u: %llu us", i,
		      b.emu.now);
		CHECK(b.rep.spent_us == b.emu.now, "random %u: every access charged",
		      i);
		CHECK(b.emu.violations == 0, "random %u: controller used correctly (%s)",
		      i, b.emu.last_violation);
		CHECK(b.chip.violations == 0 && b.chip.program_erase == 0,
		      "random %u: chip protocol (%s)", i, b.chip.last_violation);
		if (!ret) {
			ok++;
			CHECK(hm_level(&b.chip, &b.t) == 0, "random %u: ok means level 0",
			      i);
			/* the read-back may run out of time after level 0 */
			CHECK(b.rep.readback_ret ? b.rep.failed != NULL :
			      b.rep.readback_ok, "random %u: read-back", i);
			no_readback += b.rep.readback_ret != 0;
		} else {
			failed++;
			CHECK(b.rep.failed != NULL, "random %u: failure has a step", i);
		}
		resets += b.rep.nfc_reset;
	}
	printf("  random: %u restored (%u without time left for the read-back), %u gave up, %u with a controller reset\n",
	       ok, no_readback, failed, resets);
}

/* --- 4. cut points: the level tracking of ctnand_rr_main.c ---------------- */

/*
 * The glue around the shared core, as in ctnand_rr_main.c: ctrr_io_exec()
 * marks the level unknown before an operation that may change a register;
 * ctrr_setup_read_retry() and ctrr_write_level() store the core's level
 * after the call.
 */
struct glue {
	struct hm_chip chip;
	struct hynix_rr_table t;
	struct hynix_rr_state st;
	struct hynix_rr_io io;
	int hw;				/* ctrr.hw */

	unsigned int nexec;		/* bus operations and page reads so far */
	int fail_at;			/* operation that fails (write error) */
	unsigned int cut_at;		/* stop here, as a stopped CPU */
	unsigned int cut_cycles;	/* cycles of that operation that reached the chip */
	bool cut;
	struct hm_chip snap;		/* the chip at the cut */
	int snap_hw;
};

static int glue_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct glue *g = ctx;
	unsigned int idx;

	if (g->cut)
		return -EIO;			/* the CPU is stopped */
	if (ctrr_op_may_change_regs(op))	/* ctrr_io_exec() */
		g->hw = HYNIX_RR_LEVEL_UNKNOWN;
	idx = g->nexec++;
	if (idx == g->cut_at) {
		struct hynix_rr_cycle cy[HYNIX_RR_MAX_OP_CYCLES];
		int n = hynix_rr_op_cycles(op, cy, HYNIX_RR_MAX_OP_CYCLES);
		unsigned int k;

		for (k = 0; k < g->cut_cycles && (int)k < n; k++)
			hm_cycle(&g->chip, &cy[k], NULL);
		g->snap = g->chip;
		g->snap_hw = g->hw;
		g->cut = true;
		return -EIO;
	}
	if ((int)idx == g->fail_at)
		return -ETIMEDOUT;
	return hm_exec_op(&g->chip, op, buf);
}

/*
 * A page read by the controller's ECC path: no hynix_rr operation, but a
 * moment where a CPU can stop as well (between levels, between pages).
 */
static void glue_page_read(struct glue *g)
{
	if (g->cut)
		return;
	if (g->nexec++ == g->cut_at) {
		g->snap = g->chip;
		g->snap_hw = g->hw;
		g->cut = true;
	}
}

static void glue_setup(struct glue *g, int level)	/* ctrr_setup_read_retry() */
{
	hynix_rr_setup_read_retry(&g->io, &g->t, &g->st, level);
	g->hw = g->st.level;
}

static void glue_restore(struct glue *g)	/* ctrr_restore_fn() -> ctrr_write_level(0) */
{
	int ret;

	if (g->st.level == 0)
		return;
	ret = hynix_rr_restore_defaults(&g->io, &g->t);
	hynix_rr_note_set(&g->st, 0, !ret, HYNIX_RR_BY_MODULE);
	g->hw = g->st.level;
}

/* a fixed retry workload: pages that need 0..7 retries, some write errors */
static void glue_workload(struct glue *g, unsigned int seed)
{
	unsigned int s = seed, page, n, l;

	for (page = 0; page < 60 && !g->cut; page++) {
		s = s * 1103515245u + 12345u;
		n = (s >> 8) % 9;		/* levels the core steps through */
		if (n == 8)
			n = 0;
		glue_page_read(g);
		if ((s >> 20) % 7 == 0) {	/* debugfs regs: 37h read-back */
			u8 regs[HYNIX_RR_REGS];

			hynix_rr_read_regs(&g->io, regs);
		}
		for (l = 1; l <= n && !g->cut; l++) {
			glue_setup(g, (int)l);
			if (g->st.level == HYNIX_RR_LEVEL_UNKNOWN)
				break;		/* core aborts on a failed write */
			glue_page_read(g);
		}
		if (g->cut)
			break;
		if (g->st.level == HYNIX_RR_LEVEL_UNKNOWN) {
			glue_restore(g);	/* the module's restore work */
			continue;
		}
		if (n)
			glue_setup(g, 0);
		if (g->st.level == HYNIX_RR_LEVEL_UNKNOWN)
			glue_restore(g);
	}
}

static void glue_init(struct glue *g, u8 seed)
{
	u8 otp[HYNIX_RR_RAW_BYTES];

	memset(g, 0, sizeof(*g));
	hm_example_table(&g->t, seed);
	hm_make_otp(otp, &g->t);
	hm_init(&g->chip, otp, g->t.val[0]);
	g->io.exec = glue_exec;
	g->io.ctx = g;
	g->fail_at = -1;
	g->cut_at = ~0u;
	hynix_rr_state_init(&g->st);
	g->hw = 0;			/* after the probe wrote level 0 */
}

static void test_cut_points(void)
{
	static struct glue g;
	static struct bench b;
	unsigned int total, cut, variant, at0 = 0, restored = 0, runs = 0;
	unsigned int seed = 77;
	int fail_at = 157;

	/* how many operations the workload sends */
	glue_init(&g, 0x33);
	g.fail_at = fail_at;
	glue_workload(&g, seed);
	total = g.nexec;
	CHECK(total > 500, "workload: %u bus operations and page reads", total);
	CHECK(g.chip.violations == 0, "workload alone: no violation (%s)",
	      g.chip.last_violation);
	CHECK(hm_level(&g.chip, &g.t) == 0 && g.hw == 0, "workload ends at level 0");

	for (cut = 0; cut < total; cut++) {
		for (variant = 0; variant < 4; variant++) {
			int ret;

			glue_init(&g, 0x33);
			g.fail_at = fail_at;
			g.cut_at = cut;
			g.cut_cycles = variant;	/* 0..3 cycles of the operation */
			glue_workload(&g, seed);
			if (!g.cut) {
				CHECK(0, "cut %u not reached", cut);
				continue;
			}
			runs++;
			/* the invariant the emergency path relies on */
			if (g.snap_hw == 0) {
				at0++;
				CHECK(hm_level(&g.snap, &g.t) == 0,
				      "cut %u/%u: tracked level 0, chip at %d",
				      cut, variant, hm_level(&g.snap, &g.t));
				continue;
			}
			memset(&b, 0, sizeof(b));
			b.chip = g.snap;
			b.t = g.t;
			nfc_emu_init(&b.emu, &b.chip, CS, RB, &b.cfg);
			if (variant & 1) {	/* the stopped CPU's command still running */
				nfc_emu_mid_page_op(&b.emu);
				b.emu.cmd_running = true;
				b.emu.cmd_done_at = 30 + cut % 700;
			}
			ret = bench_run(&b, g.snap_hw, CTRR_PIO_BUDGET_US);
			CHECK(ret == 0 && hm_level(&b.chip, &b.t) == 0 &&
			      b.rep.readback_ok,
			      "cut %u/%u: restored from tracked level %d (%d, %s)",
			      cut, variant, g.snap_hw, ret,
			      b.rep.failed ? b.rep.failed : "-");
			CHECK(b.chip.violations == 0, "cut %u/%u: protocol (%s)", cut,
			      variant, b.chip.last_violation);
			CHECK(b.emu.violations == 0, "cut %u/%u: controller (%s)", cut,
			      variant, b.emu.last_violation);
			restored++;
		}
	}
	CHECK(at0 > 0 && restored > 0, "cuts at tracked level 0 and elsewhere");
	printf("  cut points: %u operations and page reads x 4 = %u cuts; tracked level 0 at %u (chip at level 0 every time), restored %u\n",
	       total, runs, at0, restored);
}

int main(void)
{
	test_encode();
	test_clean();
	printf("faults (level 4, budget %u us):\n", CTRR_PIO_BUDGET_US);
	test_faults();
	test_budgets();
	test_random();
	test_cut_points();
	return test_report("test_emergency");
}
