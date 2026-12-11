// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Runs every scenario of eq_common.c on the new read-retry code and prints
 * the bus trace. Built twice:
 *
 *   new_trace_core   the shared core hynix_rr.c, each operation turned into
 *                    its bus cycles by hynix_rr_op_cycles() (the Linux glue
 *                    hands the same operations to exec_op, SPEC §9.1), with
 *                    the calls the Linux glue makes (ctnand_rr_main.c):
 *                    init = hynix_rr_init_chip(), set = the setup_read_retry
 *                    hook = hynix_rr_setup_read_retry(), exit =
 *                    hynix_rr_restore_defaults() as in ctrr_write_level(0).
 *   new_trace_uboot  the U-Boot glue of patch P6 (uboot/nand_hynix_rr.c) on
 *                    the transcribed U-Boot 2023.01 nand_base/sunxi_nand
 *                    paths and the sunxi NFC model (test/uboot_env.c), board
 *                    with R/B#: init = nand_hynix_h27ucg8t2atr_rr_init(),
 *                    set = chip->setup_read_retry(), exit =
 *                    nand_hynix_rr_quiesce(). Linked with --wrap=hm_cycle so
 *                    that every cycle the environment sends passes the
 *                    common bus layer.
 *
 * "read" runs the retry part of nand_do_read_ops() for one page,
 * transcribed from U-Boot 2023.01 nand_base.c:2372-2470 (Linux 6.12/6.18
 * have the same loop, SPEC §5.1), plus P6's return to mode 0 after an
 * aborted loop in the U-Boot build.
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "eq_common.h"

#ifdef VARIANT_UBOOT
#include "uboot_env.h"
int nand_hynix_h27ucg8t2atr_rr_init(struct nand_chip *chip);
void nand_hynix_rr_quiesce(void);
#endif

static bool enabled;	/* read-retry installed after init */

#ifdef VARIANT_UBOOT
/* --- U-Boot glue ------------------------------------------------------------- */

int __real_hm_cycle(struct hm_chip *c, const struct hynix_rr_cycle *cy, u8 *din);

int __wrap_hm_cycle(struct hm_chip *c, const struct hynix_rr_cycle *cy, u8 *din)
{
	if (c != eq.chip) {
		fprintf(stderr, "new_trace: cycle for an unknown chip model\n");
		abort();
	}
	return eq_bus_cycle(cy, din);
}

/* nand_setup_read_retry(), U-Boot nand_base.c:2298-2311 */
static int hook(int level)
{
	if (level >= ub_chip.read_retries)
		return -EINVAL;
	if (!ub_chip.setup_read_retry)
		return -EOPNOTSUPP;
	return ub_chip.setup_read_retry(nand_to_mtd(&ub_chip), level);
}

static int read_retries(void)
{
	return ub_chip.read_retries;
}

static void begin(const struct eq_scenario *sc)
{
	ub_quiet = true;
	ub_setup(true, true, ub_good_id, false);
	eq_begin(sc, &ub_model, __real_hm_cycle);	/* the scenario's chip */
}

static void do_init(void)
{
	int ret = nand_hynix_h27ucg8t2atr_rr_init(&ub_chip);

	enabled = ub_chip.setup_read_retry != NULL;
	eq_note("nand_hynix_h27ucg8t2atr_rr_init returned %d, read-retry %s",
		ret, enabled ? "enabled" : "not enabled");
}

static void do_set(int level)
{
	if (!enabled) {
		eq_note("read-retry not enabled: no setup_read_retry hook");
		return;
	}
	eq_note("setup_read_retry(%d) returned %d", level,
		ub_chip.setup_read_retry(nand_to_mtd(&ub_chip), level));
}

static void do_exit(void)
{
	nand_hynix_rr_quiesce();
	eq_note("nand_hynix_rr_quiesce done");
}

#else
/* --- shared core, as the Linux glue calls it ------------------------------------ */

static struct hynix_rr_table table;
static struct hynix_rr_state state;

static int core_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	struct hynix_rr_cycle cy[HYNIX_RR_MAX_OP_CYCLES];
	int i, n;

	(void)ctx;
	n = hynix_rr_op_cycles(op, cy, HYNIX_RR_MAX_OP_CYCLES);
	if (n < 0)
		return n;
	if (eq_fault_take(cy, n))
		return -ETIMEDOUT;	/* exec_op timed out, nothing sent */
	for (i = 0; i < n; i++)
		eq_bus_cycle(&cy[i], cy[i].type == HYNIX_RR_CY_DIN ? buf : NULL);
	return 0;
}

static const struct hynix_rr_io io = { .exec = core_exec };

static int hook(int level)
{
	return hynix_rr_setup_read_retry(&io, &table, &state, level);
}

static int read_retries(void)
{
	return enabled ? HYNIX_RR_LEVELS : 0;
}

static void begin(const struct eq_scenario *sc)
{
	static struct hm_chip chip;

	eq_begin(sc, &chip, hm_cycle);
}

static void do_init(void)
{
	static u8 raw[HYNIX_RR_RAW_BYTES];
	struct hynix_rr_probe res;
	int ret;

	ret = hynix_rr_init_chip(&io, raw, raw + HYNIX_RR_HDR_BYTES, &table, &res);
	enabled = !ret;
	if (enabled)
		hynix_rr_state_init(&state);
	eq_note("hynix_rr_init_chip returned %d after %u attempts (%s), read-retry %s",
		ret, res.attempts, hynix_rr_verdict_str(res.info.verdict),
		enabled ? "enabled" : "not enabled");
}

static void do_set(int level)
{
	if (!enabled) {
		eq_note("read-retry not enabled: no setup_read_retry hook");
		return;
	}
	eq_note("hynix_rr_setup_read_retry(%d) returned %d", level, hook(level));
}

static void do_exit(void)
{
	int ret;

	if (!enabled) {
		eq_note("read-retry not enabled: nothing to restore");
		return;
	}
	ret = hynix_rr_restore_defaults(&io, &table);
	hynix_rr_note_set(&state, 0, !ret, HYNIX_RR_BY_MODULE);
	eq_note("hynix_rr_restore_defaults returned %d", ret);
}
#endif

/* --- the NAND core's retry loop for one page -------------------------------- */

static int core_read_page(uint32_t row)
{
	static uint8_t buf[EQ_PAGE_BYTES];
	int retry_mode = 0, ret = 0;
	bool ecc_fail = false;

read_retry:
	/* nand_read_page_op() + ecc.read_page(); failed = ECC stats moved */
	if (!eq_page_read(row, 0, EQ_PAGE_BYTES, buf)) {
		if (retry_mode + 1 < read_retries()) {
			retry_mode++;
			ret = hook(retry_mode);
			if (ret < 0)
				goto out;
			goto read_retry;
		}
		ecc_fail = true;
	}
	/* "Reset to retry mode 0" */
	if (retry_mode) {
		ret = hook(0);
		if (ret < 0)
			goto out;
		retry_mode = 0;
	}
out:
#ifdef VARIANT_UBOOT
	if (retry_mode)		/* P6, after the loop */
		hook(0);
#endif
	if (ret < 0)
		return ret;
	return ecc_fail ? -EBADMSG : 0;
}

static void run_scenario(const struct eq_scenario *sc)
{
	unsigned int i;

	begin(sc);
#ifdef VARIANT_UBOOT
	if (sc->uboot_na) {
		printf("# n/a %s\n", sc->uboot_na);
		eq_end();
		return;
	}
#endif
	for (i = 0; i < EQ_MAX_STEPS && sc->steps[i].kind != EQ_END; i++) {
		const struct eq_step *st = &sc->steps[i];

		eq_step(i);
		switch (st->kind) {
		case EQ_INIT:
			do_init();
			break;
		case EQ_SET:
			do_set(st->arg);
			break;
		case EQ_READ:
			eq_note("nand_do_read_ops loop returned %d",
				core_read_page(st->row));
			break;
		case EQ_EXIT:
			do_exit();
			break;
		}
	}
	eq_end();
}

int main(void)
{
	unsigned int i;
	int status;
	pid_t pid;

	for (i = 0; i < eq_nscenarios; i++) {
		fflush(stdout);
		pid = fork();
		if (pid < 0) {
			perror("fork");
			return 2;
		}
		if (!pid) {
			run_scenario(&eq_scenarios[i]);
			fflush(stdout);
			_exit(0);
		}
		if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) ||
		    WEXITSTATUS(status)) {
			printf("-- HARNESS FAILURE in %s (status 0x%x)\n\n",
			       eq_scenarios[i].id, status);
			fflush(stdout);
			return 1;
		}
	}
	return 0;
}
