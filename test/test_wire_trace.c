// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Wire trace: every bus cycle that reaches the chip model in a fixed list of
 * scenarios, printed one cycle per line. `make check` compares the output
 * with test/wire_trace.golden, so any change of a command sequence shows up
 * as a diff of that file and has to be justified against SPEC.md.
 *
 * Part 1 drives the portable core (hynix_rr.c) directly. Part 2 drives the
 * U-Boot glue through the transcribed nand_command_lp() and sunxi
 * cmd_ctrl paths (uboot_env.c), with and without an R/B# line. The Linux
 * glue is traced the same way inside QEMU (test/qemu/).
 *
 * Line format: see hm_cycle_str() in hynix_model.h.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "uboot_env.h"

/* --- trace output ---------------------------------------------------------- */

static void print_cycles(const struct hm_chip *c, unsigned int from)
{
	char line[HM_CYCLE_STR_MAX];
	unsigned int i;

	for (i = from; i < c->ncycles && i < HM_LOG_MAX; i++) {
		hm_cycle_str(&c->log[i], line, sizeof(line));
		puts(line);
	}
	if (c->ncycles > HM_LOG_MAX)
		printf("TRUNCATED at %u of %u cycles\n", HM_LOG_MAX, c->ncycles);
}

static void end_scenario(const struct hm_chip *c, unsigned int from, int ret)
{
	print_cycles(c, from);
	printf("-- %u cycles, return %d, violations %u, program/erase %u\n\n",
	       c->ncycles - from, ret, c->violations, c->program_erase);
}

/* --- part 1: the core on the bus model ------------------------------------- */

struct rig {
	struct hm_chip chip;
	struct hynix_rr_table otp_table;	/* what the OTP page holds */
	struct hynix_rr_table table;		/* what the code parsed */
	struct hynix_rr_io io;
	u8 raw[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];
	unsigned int exec_calls;
	int fail_exec_at;		/* exec call that fails, -1 = none */
	int fail_cmd;			/* bare command that always fails, -1 = none */
	int corrupt_otp_reads;		/* OTP transfers to corrupt */
};

static int rig_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct rig *r = ctx;
	unsigned int j;
	int ret;

	if ((int)r->exec_calls++ == r->fail_exec_at)
		return -ETIMEDOUT;
	if (op->type == HYNIX_RR_OP_CMD && op->cmd == r->fail_cmd)
		return -ETIMEDOUT;
	ret = hm_exec_op(&r->chip, op, buf);
	if (!ret && op->type == HYNIX_RR_OP_DIN && r->corrupt_otp_reads > 0) {
		r->corrupt_otp_reads--;
		for (j = 0; j < HYNIX_RR_COPIES; j++)
			buf[j * HYNIX_RR_COPY_BYTES + 3] ^= 0x08;
	}
	return ret;
}

static void rig_init(struct rig *r)
{
	u8 otp[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];

	memset(r, 0, sizeof(*r));
	hm_example_table(&r->otp_table, 0x58);
	hm_make_otp(otp, &r->otp_table);
	hm_init(&r->chip, otp, r->otp_table.val[0]);
	r->io.exec = rig_exec;
	r->io.ctx = r;
	r->fail_exec_at = -1;
	r->fail_cmd = -1;
}

static int rig_probe(struct rig *r)
{
	struct hynix_rr_probe res;

	return hynix_rr_init_chip(&r->io, r->raw, r->raw + HYNIX_RR_HDR_BYTES,
				  &r->table, &res);
}

static void core_scenarios(void)
{
	const unsigned int otp_ops = hynix_rr_otp_entry_nops +
				     hynix_rr_otp_exit_nops;
	static struct rig r;
	struct hynix_rr_state st;
	u8 regs[HYNIX_RR_REGS];
	unsigned int k, from;
	int ret;

	printf("== core: probe, valid table (SPEC 3, 5.1)\n");
	rig_init(&r);
	end_scenario(&r.chip, 0, rig_probe(&r));

	printf("== core: probe, first two OTP reads corrupted (SPEC 3.3)\n");
	rig_init(&r);
	r.corrupt_otp_reads = 2;
	end_scenario(&r.chip, 0, rig_probe(&r));

	printf("== core: probe, table never valid (SPEC 3.3, 8)\n");
	rig_init(&r);
	for (k = 0; k < HYNIX_RR_COPIES; k++)
		r.chip.otp[HYNIX_RR_HDR_BYTES + k * HYNIX_RR_COPY_BYTES + 70] ^= 1;
	end_scenario(&r.chip, 0, rig_probe(&r));

	/*
	 * A bus error in the OTP read is a failed attempt (SPEC 3.3): the
	 * attempt stops there, the exit sequence follows, and the next
	 * attempt reads the table. These scenarios changed when that rule
	 * replaced "a bus error ends the procedure": before, each trace ended
	 * after the exit sequence with the error returned. The bus error in
	 * the level-0 write (operations 13 and 19) still ends the procedure.
	 */
	for (k = 0; k < otp_ops + 7; k += k < otp_ops ? 1 : 6) {
		printf("== core: probe, bus error at operation %u (SPEC 3.2, 3.3)\n",
		       k + 1);
		rig_init(&r);
		r.fail_exec_at = k;
		end_scenario(&r.chip, 0, rig_probe(&r));
	}

	printf("== core: probe, the entry's 16h times out on every attempt (SPEC 3.3, 8)\n");
	rig_init(&r);
	r.fail_cmd = HYNIX_RR_CMD_APPLY;
	end_scenario(&r.chip, 0, rig_probe(&r));

	rig_init(&r);
	rig_probe(&r);
	for (k = 0; k < HYNIX_RR_LEVELS; k++) {
		printf("== core: write level %u (SPEC 5)\n", k);
		from = r.chip.ncycles;
		ret = hynix_rr_write_level(&r.io, &r.table, k);
		end_scenario(&r.chip, from, ret);
	}

	printf("== core: write level 8 (refused)\n");
	from = r.chip.ncycles;
	ret = hynix_rr_write_level(&r.io, &r.table, HYNIX_RR_LEVELS);
	end_scenario(&r.chip, from, ret);

	printf("== core: restore defaults from level 7 (SPEC 5.2)\n");
	hynix_rr_write_level(&r.io, &r.table, 7);
	from = r.chip.ncycles;
	ret = hynix_rr_restore_defaults(&r.io, &r.table);
	end_scenario(&r.chip, from, ret);

	printf("== core: level 2 write fails at its operation 4, then restore (SPEC 5.2)\n");
	r.fail_exec_at = r.exec_calls + 3;
	from = r.chip.ncycles;
	ret = hynix_rr_write_level(&r.io, &r.table, 2);
	printf("-- write returned %d\n", ret);
	ret = hynix_rr_restore_defaults(&r.io, &r.table);
	end_scenario(&r.chip, from, ret);

	/*
	 * Added with the fix for the core's next level write after a failed
	 * one: without the leading FFh the open frame of the failed write
	 * (36h, address, data, no 16h) would swallow the first register.
	 * No other scenario changed when this one was added.
	 */
	printf("== core: setup_read_retry(2) fails at its operation 4, then setup_read_retry(1) (SPEC 5.1, 5.2)\n");
	hynix_rr_state_init(&st);
	r.fail_exec_at = r.exec_calls + 3;
	from = r.chip.ncycles;
	ret = hynix_rr_setup_read_retry(&r.io, &r.table, &st, 2);
	printf("-- setup_read_retry(2) returned %d\n", ret);
	ret = hynix_rr_setup_read_retry(&r.io, &r.table, &st, 1);
	end_scenario(&r.chip, from, ret);
	hynix_rr_restore_defaults(&r.io, &r.table);

	printf("== core: register read-back (SPEC 7)\n");
	from = r.chip.ncycles;
	ret = hynix_rr_read_regs(&r.io, regs);
	end_scenario(&r.chip, from, ret);
}

/* --- part 2: the U-Boot glue on the transcribed U-Boot paths --------------- */

static void uboot_scenarios(bool rb)
{
	static const int steps[] = { 1, 2, 3, 4, 5, 6, 7, 0, 1, 0, 8, -1 };
	const char *tag = rb ? "R/B#" : "no R/B#";
	unsigned int i, from;
	int ret;

	printf("== u-boot (%s): init, valid table\n", tag);
	ub_setup(rb, true, ub_good_id, false);
	ret = nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	end_scenario(&ub_model, 0, ret);
	if (!ub_chip.setup_read_retry) {
		printf("NOT INSTALLED\n");
		return;
	}

	for (i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
		printf("== u-boot (%s): setup_read_retry(%d)\n", tag, steps[i]);
		from = ub_model.ncycles;
		ret = ub_chip.setup_read_retry(nand_to_mtd(&ub_chip), steps[i]);
		end_scenario(&ub_model, from, ret);
	}

	printf("== u-boot (%s): quiesce from level 5\n", tag);
	ub_chip.setup_read_retry(nand_to_mtd(&ub_chip), 5);
	from = ub_model.ncycles;
	nand_hynix_rr_quiesce();
	end_scenario(&ub_model, from, 0);

	printf("== u-boot (%s): quiesce at level 0\n", tag);
	from = ub_model.ncycles;
	nand_hynix_rr_quiesce();
	end_scenario(&ub_model, from, 0);

	printf("== u-boot (%s): init, table never valid, then quiesce\n", tag);
	ub_setup(rb, true, ub_good_id, true);
	ret = nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);
	nand_hynix_rr_quiesce();
	end_scenario(&ub_model, 0, ret);
}

int main(void)
{
	ub_quiet = true;	/* only the trace on stdout */
	core_scenarios();
	uboot_scenarios(true);
	uboot_scenarios(false);
	return 0;
}
