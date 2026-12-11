// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Model test: the command sequences against the bus model, the OTP probe,
 * and the retry-level stepping as driven by the NAND core.
 *
 * core_read() is a transcription of the retry logic of nand_do_read_ops()
 * in Linux 6.12.121 / 6.18.38 (nand_base.c; U-Boot 2023.01 has the same
 * loop): per page a stats snapshot, read, on a new ECC failure step to the
 * next mode while retry_mode + 1 < read_retries, else mark the failure;
 * after the page go back to mode 0; any negative return ends the loop
 * without going back to mode 0.
 *
 * hook(), wrapped_read() and run_restore() mirror what ctnand_rr_main.c does
 * around the shared core: set the level through hynix_rr_setup_read_retry(),
 * report each read with hynix_rr_note_read(), and queue the stale-level
 * restore on an abort.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hynix_rr.h"
#include "hynix_model.h"
#include "testutil.h"

#define NPAGES		64
#define CHUNKS		8	/* 8 KiB page, 1 KiB ECC steps */

struct rig {
	struct hm_chip chip;
	struct hynix_rr_table table;	/* what the chip's OTP holds */
	struct hynix_rr_table t;	/* what the code parsed */
	struct hynix_rr_state st;
	struct hynix_rr_io io;

	/* fake mtd */
	unsigned int failed;
	int read_retries;
	u8 good_mask[NPAGES];	/* bit L: page decodes at level L */

	/* fault injection */
	int fail_exec_at;	/* exec call index that fails, -1 none */
	int fail_op_at;		/* this operation of every OTP read fails, -1 none */
	int fail_exec_err;
	int fail_read_at;	/* driver read index that returns -EIO */
	unsigned int exec_calls;
	unsigned int reads;
	int corrupt_otp_reads;	/* corrupt this many OTP transfers */

	/* trace */
	int levels_set[64];
	unsigned int nlevels_set;
	bool restore_queued;
};

/*
 * Position of @op in the OTP read (entry operations, then exit operations),
 * or -1. The core passes pointers into its two tables; the reset of a
 * restore is a different object.
 */
static int rig_otp_op_index(const struct rig *r, const struct hynix_rr_op *op)
{
	(void)r;
	if (op >= hynix_rr_otp_entry_ops &&
	    op < hynix_rr_otp_entry_ops + hynix_rr_otp_entry_nops)
		return (int)(op - hynix_rr_otp_entry_ops);
	if (op >= hynix_rr_otp_exit_ops &&
	    op < hynix_rr_otp_exit_ops + hynix_rr_otp_exit_nops)
		return (int)(hynix_rr_otp_entry_nops + (op - hynix_rr_otp_exit_ops));
	return -1;
}

static int rig_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct rig *r = ctx;
	unsigned int idx = r->exec_calls++;
	int ret;

	if ((int)idx == r->fail_exec_at)
		return r->fail_exec_err;
	if (r->fail_op_at >= 0 && rig_otp_op_index(r, op) == r->fail_op_at)
		return r->fail_exec_err;
	ret = hm_exec_op(&r->chip, op, buf);
	if (!ret && op->type == HYNIX_RR_OP_DIN && r->corrupt_otp_reads > 0) {
		unsigned int j;

		r->corrupt_otp_reads--;
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			buf[j * HYNIX_RR_COPY_BYTES + 3] ^= 0x08;
	}
	return ret;
}

static void rig_init(struct rig *r, u8 seed)
{
	u8 otp[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];

	memset(r, 0, sizeof(*r));
	hm_example_table(&r->table, seed);
	hm_make_otp(otp, &r->table);
	hm_init(&r->chip, otp, r->table.val[0]);
	r->io.exec = rig_exec;
	r->io.ctx = r;
	r->fail_exec_at = -1;
	r->fail_op_at = -1;
	r->fail_read_at = -1;
	r->read_retries = HYNIX_RR_LEVELS;
	hynix_rr_state_init(&r->st);
}

/* the controller's ECC page read: outcome from the chip's current level */
static int drv_read_page(struct rig *r, int page)
{
	int lvl = hm_level(&r->chip, &r->t);
	unsigned int idx = r->reads++;

	if ((int)idx == r->fail_read_at)
		return -EIO;
	if (lvl < 0 || !(r->good_mask[page] & (1u << lvl))) {
		r->failed += CHUNKS;
		return 0;
	}
	return 3;	/* max bitflips of a clean read */
}

/* ctnand_rr_main.c: ctrr_read_page() */
static int wrapped_read(struct rig *r, int page)
{
	unsigned int before = r->failed;
	int ret = drv_read_page(r, page);
	enum hynix_rr_read_result res;

	if (ret < 0)
		res = HYNIX_RR_READ_IO_ERR;
	else if (r->failed != before)
		res = HYNIX_RR_READ_ECC_FAIL;
	else
		res = HYNIX_RR_READ_OK;
	hynix_rr_note_read(&r->st, res);
	if (ret < 0 && r->st.stale)
		r->restore_queued = true;
	return ret;
}

/* ctnand_rr_main.c: ctrr_setup_read_retry() */
static int hook(struct rig *r, int level)
{
	int ret;

	if (r->nlevels_set < 64)
		r->levels_set[r->nlevels_set++] = level;
	ret = hynix_rr_setup_read_retry(&r->io, &r->t, &r->st, level);
	if (ret)
		r->restore_queued = true;
	return ret;
}

/* nand_do_read_ops(), retry part (see header comment) */
static int core_read(struct rig *r, int first, int n)
{
	int page = first, retry_mode = 0, ret = 0;
	unsigned int max_bitflips = 0;
	int ecc_fail = 0;

	while (1) {
		unsigned int snap = r->failed;

read_retry:
		ret = wrapped_read(r, page);
		if (ret < 0)
			break;
		if (r->failed - snap) {
			if (retry_mode + 1 < r->read_retries) {
				retry_mode++;
				ret = hook(r, retry_mode);
				if (ret < 0)
					break;
				r->failed = snap;
				goto read_retry;
			} else {
				ecc_fail = 1;
			}
		}
		if ((unsigned int)ret > max_bitflips)
			max_bitflips = ret;
		n--;
		if (retry_mode) {
			ret = hook(r, 0);
			if (ret < 0)
				break;
			retry_mode = 0;
		}
		if (!n)
			break;
		page++;
	}
	if (ret < 0)
		return ret;
	if (ecc_fail)
		return -EBADMSG;
	return max_bitflips;
}

/* ctnand_rr_main.c: ctrr_restore_fn(), runs once the core released the chip */
static void run_restore(struct rig *r)
{
	int ret;

	if (!r->restore_queued)
		return;
	r->restore_queued = false;
	if (r->st.level == 0)
		return;
	ret = hynix_rr_restore_defaults(&r->io, &r->t);
	hynix_rr_note_set(&r->st, 0, ret == 0, HYNIX_RR_BY_MODULE);
}

static int probe(struct rig *r, struct hynix_rr_probe *res)
{
	u8 hdr[HYNIX_RR_HDR_BYTES], otp[HYNIX_RR_OTP_BYTES];

	return hynix_rr_init_chip(&r->io, hdr, otp, &r->t, res);
}

static unsigned long sum_recovered_at(const struct hynix_rr_stats *s)
{
	unsigned long sum = 0;
	int l;

	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		sum += s->recovered_at[l];
	return sum;
}

static void check_invariants(struct rig *r, const char *what)
{
	const struct hynix_rr_stats *s = &r->st.st;

	CHECK(r->chip.violations == 0, "%s: no protocol violation (%s)", what,
	      r->chip.last_violation);
	CHECK(r->chip.program_erase == 0, "%s: no program/erase opcode", what);
	CHECK(!r->st.in_seq, "%s: no open sequence", what);
	CHECK(s->sequences == s->recovered + s->exhausted + s->io_aborts +
	      s->set_aborts, "%s: sequences %lu = rec %lu + exh %lu + io %lu + set %lu",
	      what, s->sequences, s->recovered, s->exhausted, s->io_aborts,
	      s->set_aborts);
	CHECK(sum_recovered_at(s) == s->recovered, "%s: recovered_at sums", what);
	CHECK(s->recovered_at[0] == 0, "%s: recovered_at[0] unused", what);
	CHECK(s->out_of_order == 0, "%s: core stepping in order", what);
}

/* --- sequences ----------------------------------------------------------- */

struct expect_cy {
	u8 type;
	u8 byte;
	u16 len;
};

#define C(b)	{ HYNIX_RR_CY_CMD, (b), 0 }
#define A(b)	{ HYNIX_RR_CY_ADDR, (b), 0 }
#define O(b)	{ HYNIX_RR_CY_DOUT, (b), 0 }
#define I(n)	{ HYNIX_RR_CY_DIN, 0, (n) }
#define W	{ HYNIX_RR_CY_WAIT, 0, 0 }

/* vendor :956-1075, written out by hand from the vendor source */
static const struct expect_cy vendor_otp_read[] = {
	C(0xff), W,				/* :956-960 */
	C(0x36), A(0xff), O(0x40),		/* :962-970 */
	A(0xcc),				/* :972-978 */
	O(0x4d),				/* :980-986 */
	C(0x16), C(0x17), C(0x04), C(0x19),	/* :988-1004 */
	C(0x00),				/* :1006-1009 */
	A(0x00), A(0x00), A(0x00), A(0x02), A(0x00),	/* :1011-1021 */
	C(0x30), W, I(2),			/* :1023-1029 */
	I(1024),				/* :1036-1040 */
	C(0xff), W,				/* :1065-1069 */
	C(0x38), W,				/* :1071-1075 */
};

static void test_sequences(void)
{
	struct rig r;
	struct hynix_rr_probe res;
	struct hynix_rr_op ops[HYNIX_RR_SET_LEVEL_OPS];
	unsigned int i, n, l;
	int ret;

	rig_init(&r, 0x30);
	ret = probe(&r, &res);
	CHECK(ret == 0, "probe ok (%d)", ret);
	n = sizeof(vendor_otp_read) / sizeof(vendor_otp_read[0]);
	CHECK(r.chip.ncycles >= n, "enough cycles");
	for (i = 0; i < n && i < r.chip.ncycles; i++) {
		const struct hynix_rr_cycle *c = &r.chip.log[i];

		CHECK(c->type == vendor_otp_read[i].type &&
		      c->byte == vendor_otp_read[i].byte &&
		      c->len == vendor_otp_read[i].len,
		      "OTP read cycle %u: got %u/%02x/%u want %u/%02x/%u", i,
		      c->type, c->byte, c->len, vendor_otp_read[i].type,
		      vendor_otp_read[i].byte, vendor_otp_read[i].len);
	}
	/* then level 0: 8 x (36h, reg, val, 16h), vendor :845-884 */
	CHECK(r.chip.ncycles == n + 8 * 4, "OTP read + one level write: %u cycles",
	      r.chip.ncycles);
	for (i = 0; i < 8; i++) {
		const struct hynix_rr_cycle *c = &r.chip.log[n + 4 * i];

		CHECK(c[0].type == HYNIX_RR_CY_CMD && c[0].byte == 0x36 &&
		      c[1].type == HYNIX_RR_CY_ADDR &&
		      c[1].byte == hynix_rr_reg_addr[i] &&
		      c[2].type == HYNIX_RR_CY_DOUT &&
		      c[2].byte == r.table.val[0][i] &&
		      c[3].type == HYNIX_RR_CY_CMD && c[3].byte == 0x16,
		      "level 0 frame %u", i);
	}
	CHECK(hm_level(&r.chip, &r.table) == 0, "chip at level 0 after probe");
	CHECK(r.chip.reg[0xcc] == r.table.val[0][0],
	      "register CCh restored from 4Dh");
	CHECK(r.chip.otp_reads == 1 && r.chip.otp_exits == 1, "one OTP read, one exit");
	check_invariants(&r, "sequences");

	/* every level, and the allow-list */
	for (l = 0; l < HYNIX_RR_LEVELS; l++) {
		n = hynix_rr_build_set_level(&r.t, l, ops);
		CHECK(n == 16, "level %u: 16 ops", l);
		for (i = 0; i < n; i++)
			CHECK(hynix_rr_op_allowed(&ops[i]), "level %u op %u allowed",
			      l, i);
		CHECK(hynix_rr_write_level(&r.io, &r.t, l) == 0, "write level %u", l);
		CHECK(hm_level(&r.chip, &r.table) == (int)l, "chip at level %u", l);
	}
	CHECK(hynix_rr_build_set_level(&r.t, 8, ops) == 0, "level 8 rejected");
	CHECK(hynix_rr_write_level(&r.io, &r.t, 8) == -EINVAL, "write level 8 fails");

	for (i = 0; i < hynix_rr_otp_entry_nops; i++)
		CHECK(hynix_rr_op_allowed(&hynix_rr_otp_entry_ops[i]), "entry op %u", i);
	for (i = 0; i < hynix_rr_otp_exit_nops; i++)
		CHECK(hynix_rr_op_allowed(&hynix_rr_otp_exit_ops[i]), "exit op %u", i);
	{
		static const u8 forbidden[] = { 0x80, 0x81, 0x85, 0x10, 0x11,
						0x15, 0x1a, 0x60, 0xd0, 0xd1,
						0x70, 0x90, 0xef, 0xee, 0x00,
						0x30, 0x36, 0x38 };
		struct hynix_rr_op op;

		for (i = 0; i < sizeof(forbidden); i++) {
			memset(&op, 0, sizeof(op));
			op.type = HYNIX_RR_OP_CMD;
			op.cmd = forbidden[i];
			CHECK(!hynix_rr_op_allowed(&op), "bare %02xh refused",
			      forbidden[i]);
			op.type = HYNIX_RR_OP_CMD_ADDR_DOUT;
			CHECK(!hynix_rr_op_allowed(&op) || forbidden[i] == 0x36,
			      "%02xh+addr+data refused", forbidden[i]);
			op.type = HYNIX_RR_OP_CMD_WAIT;
			CHECK(!hynix_rr_op_allowed(&op) || forbidden[i] == 0x38,
			      "%02xh+wait refused", forbidden[i]);
			if (!hynix_rr_op_allowed(&op))
				CHECK(hynix_rr_exec(&r.io, &op, NULL) == -EINVAL,
				      "exec refuses %02xh", forbidden[i]);
		}
		memset(&op, 0, sizeof(op));
		op.type = HYNIX_RR_OP_READ_PAGE;
		op.page = 0x201;
		op.len = 2;
		CHECK(!hynix_rr_op_allowed(&op), "read of another page refused");
		op.type = 0x7f;
		CHECK(!hynix_rr_op_allowed(&op), "unknown op type refused");
	}

	/* register read-back (37h) returns what was written */
	{
		u8 regs[HYNIX_RR_REGS];

		CHECK(hynix_rr_write_level(&r.io, &r.t, 5) == 0, "level 5");
		CHECK(hynix_rr_read_regs(&r.io, regs) == 0, "read regs");
		CHECK(!memcmp(regs, r.table.val[5], 8), "37h read-back = level 5");
	}
	CHECK(r.chip.violations == 0, "no violations (%s)", r.chip.last_violation);
}

/* --- probe failure paths ------------------------------------------------- */

static void test_probe_failures(void)
{
	struct rig r;
	const unsigned int otp_ops = hynix_rr_otp_entry_nops +
				     hynix_rr_otp_exit_nops;
	struct hynix_rr_probe res;
	unsigned int k, cyc;
	int ret;

	/* all copies corrupted on every read: 5 attempts, nothing written */
	rig_init(&r, 0x40);
	for (k = 0; k < HYNIX_RR_COPIES; k++)
		r.chip.otp[2 + k * 128 + 70] ^= 0x01;
	ret = probe(&r, &res);
	CHECK(ret == -EBADMSG, "bad OTP -> -EBADMSG (%d)", ret);
	CHECK(res.attempts == HYNIX_RR_OTP_ATTEMPTS, "%u attempts", res.attempts);
	CHECK(res.info.verdict == HYNIX_RR_TOO_FEW_COPIES, "verdict");
	CHECK(r.chip.otp_reads == 5 && r.chip.otp_exits == 5, "5 reads, 5 exits");
	cyc = r.chip.ncycles;
	CHECK(r.chip.log[cyc - 4].type == HYNIX_RR_CY_CMD &&
	      r.chip.log[cyc - 4].byte == 0xff &&
	      r.chip.log[cyc - 2].type == HYNIX_RR_CY_CMD &&
	      r.chip.log[cyc - 2].byte == 0x38, "last commands are FFh, 38h");
	CHECK(r.chip.commits == 5, "only the 5 OTP unlock frames were committed");
	CHECK(r.chip.reg[0xcc] == 0x4d && r.chip.reg[0xff] == 0x40,
	      "model: unlock values remain after a refused probe (SPEC §8)");
	CHECK(r.chip.violations == 0, "no violations (%s)", r.chip.last_violation);

	/* header wrong (e.g. the entry sequence is not understood) */
	rig_init(&r, 0x41);
	r.chip.otp[1] = 0x07;
	ret = probe(&r, &res);
	CHECK(ret == -EBADMSG && res.info.verdict == HYNIX_RR_BAD_HEADER,
	      "bad header refused");

	/* transient corruption on the first two transfers */
	rig_init(&r, 0x42);
	r.corrupt_otp_reads = 2;
	ret = probe(&r, &res);
	CHECK(ret == 0 && res.attempts == 3, "succeeds on attempt 3 (%d, %u)",
	      ret, res.attempts);
	CHECK(hm_level(&r.chip, &r.table) == 0, "level 0 written");

	/*
	 * A transient bus error at every possible position of the first OTP
	 * read: that attempt stops and sends the exit sequence, the second
	 * attempt reads the table (SPEC §3.3).
	 */
	for (k = 0; k < otp_ops; k++) {
		/* operations of attempt 1: up to the failing one, then the exit */
		unsigned int first = k < hynix_rr_otp_entry_nops ?
				     k + 1 + hynix_rr_otp_exit_nops : otp_ops;

		rig_init(&r, 0x43);
		r.fail_exec_at = k;
		r.fail_exec_err = -ETIMEDOUT;
		ret = probe(&r, &res);
		CHECK(ret == 0, "transient error at op %u: table accepted (%d)",
		      k, ret);
		CHECK(res.attempts == 2 && res.bus_errors == 1 &&
		      res.bus_error == -ETIMEDOUT,
		      "op %u: one failed attempt, then success (%u, %u)", k,
		      res.attempts, res.bus_errors);
		CHECK(r.exec_calls == first + otp_ops + HYNIX_RR_SET_LEVEL_OPS,
		      "op %u: exit sent, full second read, level 0 (%u calls)",
		      k, r.exec_calls);
		CHECK(!memcmp(&r.t, &r.table, sizeof(r.t)) &&
		      hm_level(&r.chip, &r.table) == 0,
		      "op %u: the chip's table, level 0 written", k);
		/* a failing exit operation is the one that is missing */
		CHECK(r.chip.otp_exits == (k < hynix_rr_otp_entry_nops ? 2 : 1),
		      "op %u: FFh, 38h after each attempt (%u)", k,
		      r.chip.otp_exits);
		/* the model objects to 38h without the FFh that failed */
		CHECK(r.chip.violations == (k == hynix_rr_otp_entry_nops ? 1 : 0),
		      "op %u: clean bus after the failed attempt (%s)", k,
		      r.chip.last_violation);
	}

	/* a bus error on every attempt: 5 attempts, then give up cleanly */
	for (k = 0; k < otp_ops; k++) {
		rig_init(&r, 0x45);
		r.fail_op_at = k;
		r.fail_exec_err = -ETIMEDOUT;
		ret = probe(&r, &res);
		CHECK(ret == -ETIMEDOUT, "permanent error at op %u returned (%d)",
		      k, ret);
		CHECK(res.attempts == HYNIX_RR_OTP_ATTEMPTS &&
		      res.bus_errors == HYNIX_RR_OTP_ATTEMPTS,
		      "op %u: 5 attempts, 5 bus errors (%u, %u)", k,
		      res.attempts, res.bus_errors);
		CHECK(r.chip.commits <= HYNIX_RR_OTP_ATTEMPTS,
		      "op %u: no level written (%u commits)", k, r.chip.commits);
		cyc = r.chip.ncycles;
		CHECK(k == otp_ops - 1 ||
		      (r.chip.log[cyc - 2].type == HYNIX_RR_CY_CMD &&
		       r.chip.log[cyc - 2].byte == 0x38),
		      "op %u: the last command is 38h", k);
	}

	/* invalid tables, then a bus error on the last attempt: its error */
	rig_init(&r, 0x46);
	r.corrupt_otp_reads = 4;
	r.fail_exec_at = 4 * otp_ops + 8;	/* attempt 5, READ PAGE */
	r.fail_exec_err = -EIO;
	ret = probe(&r, &res);
	CHECK(ret == -EIO && res.attempts == 5 && res.bus_errors == 1 &&
	      res.info.verdict == HYNIX_RR_TOO_FEW_COPIES,
	      "4 invalid reads + 1 bus error: the bus error is returned (%d)", ret);

	/* bus error while writing level 0 after a good read */
	rig_init(&r, 0x44);
	r.fail_exec_at = hynix_rr_otp_entry_nops + hynix_rr_otp_exit_nops + 5;
	r.fail_exec_err = -EIO;
	ret = probe(&r, &res);
	CHECK(ret == -EIO && res.bus_error == -EIO, "level-0 write error reported");
}

/* --- stepping ------------------------------------------------------------ */

static void enable(struct rig *r)
{
	struct hynix_rr_probe res;

	CHECK(probe(r, &res) == 0, "probe");
	hynix_rr_state_init(&r->st);
	r->nlevels_set = 0;
}

static void test_each_first_good_level(void)
{
	int g, i;

	for (g = 0; g <= HYNIX_RR_LEVELS; g++) {	/* 8 = never good */
		struct rig r;
		int ret;

		rig_init(&r, 0x50);
		enable(&r);
		r.good_mask[5] = g < HYNIX_RR_LEVELS ? (u8)(0xff << g) : 0;
		ret = core_read(&r, 5, 1);
		run_restore(&r);
		if (g == 0) {
			CHECK(ret == 3, "g=0 clean read");
			CHECK(r.nlevels_set == 0, "g=0: hook not called");
			CHECK(r.st.st.sequences == 0, "g=0: no sequence");
		} else if (g < HYNIX_RR_LEVELS) {
			CHECK(ret == 3, "g=%d recovered read returns bitflips (%d)", g, ret);
			CHECK((int)r.nlevels_set == g + 1, "g=%d: %u hook calls", g,
			      r.nlevels_set);
			for (i = 0; i < g; i++)
				CHECK(r.levels_set[i] == i + 1, "g=%d step %d", g, i);
			CHECK(r.levels_set[g] == 0, "g=%d: back to 0", g);
			CHECK(r.st.st.recovered_at[g] == 1 && r.st.st.recovered == 1,
			      "g=%d: recovered at %d", g, g);
			CHECK(r.st.st.attempts == (unsigned long)g, "g=%d attempts", g);
		} else {
			CHECK(ret == -EBADMSG, "never good -> -EBADMSG (%d)", ret);
			CHECK(r.nlevels_set == 8, "7 retries and back to 0");
			CHECK(r.st.st.exhausted == 1 && r.st.st.recovered == 0,
			      "exhausted counted");
			CHECK(r.st.st.attempts == 7, "7 attempts");
		}
		CHECK(hm_level(&r.chip, &r.table) == 0, "g=%d: chip at level 0", g);
		CHECK(r.st.level == 0 && !r.st.stale, "g=%d: state level 0", g);
		check_invariants(&r, "first-good");
	}
}

static void test_multi_page(void)
{
	struct rig r;
	int ret;

	rig_init(&r, 0x60);
	enable(&r);
	r.good_mask[10] = 0x01;		/* clean */
	r.good_mask[11] = 0x08;		/* only level 3 */
	r.good_mask[12] = 0x01;
	r.good_mask[13] = 0x80;		/* only level 7 */
	r.good_mask[14] = 0x00;		/* never */
	r.good_mask[15] = 0x06;		/* levels 1, 2 */
	ret = core_read(&r, 10, 6);
	run_restore(&r);
	CHECK(ret == -EBADMSG, "one exhausted page -> -EBADMSG");
	CHECK(r.st.st.sequences == 4, "4 sequences (%lu)", r.st.st.sequences);
	CHECK(r.st.st.recovered_at[3] == 1 && r.st.st.recovered_at[7] == 1 &&
	      r.st.st.recovered_at[1] == 1 && r.st.st.exhausted == 1,
	      "outcomes by level");
	CHECK(r.st.st.attempts == 3 + 7 + 7 + 1, "attempts %lu", r.st.st.attempts);
	CHECK(hm_level(&r.chip, &r.table) == 0, "chip at level 0");
	check_invariants(&r, "multi-page");
}

static void test_io_error_abort(void)
{
	struct rig r;
	int ret;

	/* read at level 2 returns -EIO: the core stops without mode 0 */
	rig_init(&r, 0x70);
	enable(&r);
	r.good_mask[3] = 0x10;
	r.fail_read_at = 2;		/* reads: L0, L1, L2(err) */
	ret = core_read(&r, 3, 1);
	CHECK(ret == -EIO, "io error returned (%d)", ret);
	CHECK(hm_level(&r.chip, &r.table) == 2, "core left the chip at level 2");
	CHECK(r.st.stale && r.st.level == 2, "state: stale at 2");
	CHECK(r.restore_queued, "restore queued");
	CHECK(r.st.st.io_aborts == 1, "io abort counted");

	/* a read before the restore runs is a stale read */
	r.good_mask[4] = 0xff;
	ret = core_read(&r, 4, 1);
	CHECK(ret == 3 && r.st.st.stale_reads == 1, "stale read counted");
	run_restore(&r);
	CHECK(hm_level(&r.chip, &r.table) == 0, "restore wrote level 0");
	CHECK(r.st.st.stale_restores == 1 && !r.st.stale && r.st.level == 0,
	      "stale restore counted");
	check_invariants(&r, "io-abort");
}

static void test_set_error_abort(void)
{
	struct rig r;
	int ret;
	unsigned int base;

	rig_init(&r, 0x71);
	enable(&r);
	r.good_mask[0] = 0x20;
	/* fail op 3 of the level-2 write (it is half written) */
	base = r.exec_calls;
	r.fail_exec_at = base + 16 + 3;
	r.fail_exec_err = -ETIMEDOUT;
	ret = core_read(&r, 0, 1);
	CHECK(ret == -ETIMEDOUT, "set error returned (%d)", ret);
	CHECK(hm_level(&r.chip, &r.table) < 0, "chip in a mixed state");
	CHECK(r.st.level == HYNIX_RR_LEVEL_UNKNOWN && r.st.stale, "state unknown");
	CHECK(r.st.st.set_errors == 1 && r.st.st.set_aborts == 1, "set abort");
	run_restore(&r);
	CHECK(hm_level(&r.chip, &r.table) == 0, "restore wrote level 0");
	check_invariants(&r, "set-abort");

	/* failing mode-0 write after a recovery: outcome already counted */
	rig_init(&r, 0x72);
	enable(&r);
	r.good_mask[0] = 0x02;
	base = r.exec_calls;
	r.fail_exec_at = base + 16;	/* first op of the level-0 write */
	r.fail_exec_err = -EIO;
	ret = core_read(&r, 0, 1);
	CHECK(ret == -EIO, "mode-0 error returned");
	CHECK(r.st.st.recovered_at[1] == 1 && r.st.st.set_aborts == 0 &&
	      r.st.st.set_errors == 1, "recovered, then set error");
	run_restore(&r);
	CHECK(hm_level(&r.chip, &r.table) == 0, "restored");
	check_invariants(&r, "mode0-error");
}

static void test_out_of_order(void)
{
	struct hynix_rr_state s;

	hynix_rr_state_init(&s);
	hynix_rr_note_set(&s, 3, true, HYNIX_RR_BY_CORE);
	CHECK(s.st.out_of_order == 1, "start at 3 flagged");
	hynix_rr_note_set(&s, 4, true, HYNIX_RR_BY_CORE);
	CHECK(s.st.out_of_order == 1, "3 -> 4 in order");
	hynix_rr_note_set(&s, 0, true, HYNIX_RR_BY_CORE);
	CHECK(s.st.out_of_order == 2, "back to 0 without an outcome flagged");
	hynix_rr_note_set(&s, 5, true, HYNIX_RR_BY_MODULE);	/* forced */
	hynix_rr_note_read(&s, HYNIX_RR_READ_OK);
	CHECK(s.st.stale_reads == 1 && s.st.attempts == 0,
	      "forced level reads are not attempts");
	hynix_rr_note_set(&s, 0, true, HYNIX_RR_BY_MODULE);
	CHECK(s.st.stale_restores == 0, "un-forcing is not a stale restore");
}

/*
 * hynix_rr_setup_read_retry() does not write a level the chip is known to
 * hold, and writes in every other case.
 */
static void test_skip_same_level(void)
{
	struct rig r;
	unsigned int calls;
	int ret;

	/*
	 * The one case the core can produce: a read error at level 1, then
	 * the next failing page before the restore has run.
	 */
	rig_init(&r, 0x73);
	enable(&r);
	r.good_mask[3] = 0x10;
	r.fail_read_at = 1;		/* reads: L0, L1(err) */
	ret = core_read(&r, 3, 1);
	CHECK(ret == -EIO && r.st.level == 1 && r.st.stale,
	      "skip: read error left the chip at level 1 (%d)", ret);
	r.fail_read_at = -1;
	r.good_mask[4] = 0x04;		/* decodes at level 2 only */
	calls = r.exec_calls;
	r.nlevels_set = 0;
	ret = core_read(&r, 4, 1);
	CHECK(ret == 3, "skip: next page recovered (%d)", ret);
	CHECK(r.nlevels_set == 3 && r.levels_set[0] == 1 &&
	      r.levels_set[1] == 2 && r.levels_set[2] == 0,
	      "skip: core stepped 1, 2, 0");
	CHECK(r.exec_calls - calls == 2 * HYNIX_RR_SET_LEVEL_OPS,
	      "skip: level 1 not written again, 2 and 0 written (%u ops)",
	      r.exec_calls - calls);
	CHECK(r.st.st.set_skipped == 1, "skip: counted");
	CHECK(r.st.st.sequences == 2 && r.st.st.recovered_at[2] == 1 &&
	      r.st.st.stale_reads == 1, "skip: accounted like a written level");
	CHECK(hm_level(&r.chip, &r.table) == 0 && r.st.level == 0 && !r.st.stale,
	      "skip: chip and state at level 0");
	run_restore(&r);
	CHECK(r.exec_calls - calls == 2 * HYNIX_RR_SET_LEVEL_OPS,
	      "skip: the queued restore finds level 0 and sends nothing");
	check_invariants(&r, "skip");

	/* after a failed write the level is unknown: always written */
	rig_init(&r, 0x74);
	enable(&r);
	r.fail_exec_at = r.exec_calls + 5;	/* 16h of the third register */
	r.fail_exec_err = -EIO;
	ret = hynix_rr_setup_read_retry(&r.io, &r.t, &r.st, 3);
	CHECK(ret == -EIO && r.st.level == HYNIX_RR_LEVEL_UNKNOWN,
	      "skip: failed write makes the level unknown");
	calls = r.exec_calls;
	ret = hynix_rr_setup_read_retry(&r.io, &r.t, &r.st, 3);
	CHECK(ret == 0 && r.exec_calls - calls == 1 + HYNIX_RR_SET_LEVEL_OPS &&
	      hm_level(&r.chip, &r.table) == 3 && r.st.st.set_skipped == 0,
	      "skip: unknown level: FFh, then the level in full (%u ops)",
	      r.exec_calls - calls);
	CHECK(r.chip.violations == 0,
	      "skip: FFh closed the frame the failed write left open (%s)",
	      r.chip.last_violation);
	CHECK(r.st.level == 3 && !r.st.stale, "skip: level known again");
	calls = r.exec_calls;
	ret = hynix_rr_setup_read_retry(&r.io, &r.t, &r.st, 3);
	CHECK(ret == 0 && r.exec_calls == calls && r.st.st.set_skipped == 1 &&
	      hm_level(&r.chip, &r.table) == 3,
	      "skip: the same level again is not written");

	/* out of range: refused, nothing sent, state untouched */
	ret = hynix_rr_setup_read_retry(&r.io, &r.t, &r.st, HYNIX_RR_LEVELS);
	CHECK(ret == -EINVAL && r.exec_calls == calls && r.st.level == 3,
	      "skip: level 8 refused");
	ret = hynix_rr_setup_read_retry(&r.io, &r.t, &r.st, -1);
	CHECK(ret == -EINVAL && r.exec_calls == calls && r.st.level == 3,
	      "skip: level -1 refused");

	/* a restore is always sent in full, also at level 0 (SPEC §5.2) */
	ret = hynix_rr_setup_read_retry(&r.io, &r.t, &r.st, 0);
	CHECK(ret == 0 && r.st.level == 0, "skip: back to level 0");
	calls = r.exec_calls;
	ret = hynix_rr_restore_defaults(&r.io, &r.t);
	CHECK(ret == 0 && r.exec_calls - calls == 1 + HYNIX_RR_SET_LEVEL_OPS,
	      "skip: restore at level 0 still sends FFh and level 0 (%u ops)",
	      r.exec_calls - calls);
	CHECK(r.chip.violations == 0 && r.chip.program_erase == 0,
	      "skip: clean bus (%s)", r.chip.last_violation);
}

static unsigned int rnd_state = 777;

static unsigned int rnd(void)
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return rnd_state >> 8;
}

/* random reads; the outcome of every page is predicted independently */
static void test_random(void)
{
	struct rig r;
	unsigned int iter;
	unsigned long exp_rec[HYNIX_RR_LEVELS] = { 0 }, exp_exh = 0, exp_att = 0;

	rig_init(&r, 0x80);
	enable(&r);
	for (iter = 0; iter < 20000; iter++) {
		int first = rnd() % (NPAGES - 8), n = 1 + rnd() % 8, p, ret;
		int exp_ret = 3;
		bool inject = (rnd() % 50) == 0;

		for (p = first; p < first + n; p++) {
			unsigned int k = rnd() % 10;

			r.good_mask[p] = k < 6 ? 0xff : (u8)(rnd() & 0xfe);
		}
		if (inject) {
			r.fail_read_at = r.reads + rnd() % 6;
			ret = core_read(&r, first, n);
			r.fail_read_at = -1;
			run_restore(&r);
			CHECK(hm_level(&r.chip, &r.table) == 0,
			      "iter %u: level 0 after injected abort", iter);
			/* resync the expectation with what was counted */
			memcpy(exp_rec, r.st.st.recovered_at, sizeof(exp_rec));
			exp_exh = r.st.st.exhausted;
			exp_att = r.st.st.attempts;
			continue;
		}
		for (p = first; p < first + n; p++) {
			u8 m = r.good_mask[p];
			int l;

			if (m & 1)
				continue;
			for (l = 1; l < HYNIX_RR_LEVELS; l++)
				if (m & (1u << l))
					break;
			exp_att += l < HYNIX_RR_LEVELS ? (unsigned long)l : 7;
			if (l < HYNIX_RR_LEVELS)
				exp_rec[l]++;
			else {
				exp_exh++;
				exp_ret = -EBADMSG;
			}
		}
		ret = core_read(&r, first, n);
		run_restore(&r);
		CHECK(ret == exp_ret, "iter %u: return %d, expected %d", iter, ret,
		      exp_ret);
		CHECK(hm_level(&r.chip, &r.table) == 0, "iter %u: level 0", iter);
		CHECK(!memcmp(exp_rec, r.st.st.recovered_at, sizeof(exp_rec)) &&
		      exp_exh == r.st.st.exhausted && exp_att == r.st.st.attempts,
		      "iter %u: counters match the prediction", iter);
		if (test_failures > 20)
			break;
	}
	check_invariants(&r, "random");
	printf("  random: %lu sequences, %lu recovered, %lu exhausted, %lu io aborts, %lu stale restores\n",
	       r.st.st.sequences, r.st.st.recovered, r.st.st.exhausted,
	       r.st.st.io_aborts, r.st.st.stale_restores);
}

int main(void)
{
	test_sequences();
	test_probe_failures();
	test_each_first_good_level();
	test_multi_page();
	test_io_error_abort();
	test_set_error_abort();
	test_out_of_order();
	test_skip_same_level();
	test_random();
	return test_report("test_retry_model");
}
