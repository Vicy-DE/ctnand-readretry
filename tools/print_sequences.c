// SPDX-License-Identifier: GPL-2.0
/*
 * Print every bus cycle the read-retry code can send, from the same tables
 * the module and the U-Boot patch use. For reviewing a bench step:
 *   ./print_sequences            sequences with example level values
 *   ./print_sequences table.bin  level values from a saved otp_raw blob
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hynix_rr.h"

static void print_op(unsigned int n, const struct hynix_rr_op *op)
{
	static const char * const names[] = {
		[HYNIX_RR_OP_RESET] = "RESET",
		[HYNIX_RR_OP_CMD] = "CMD",
		[HYNIX_RR_OP_CMD_WAIT] = "CMD_WAIT",
		[HYNIX_RR_OP_CMD_ADDR_DOUT] = "CMD_ADDR_DOUT",
		[HYNIX_RR_OP_ADDR] = "ADDR",
		[HYNIX_RR_OP_DOUT] = "DOUT",
		[HYNIX_RR_OP_CMD_ADDR_DIN] = "CMD_ADDR_DIN",
		[HYNIX_RR_OP_READ_PAGE] = "READ_PAGE",
		[HYNIX_RR_OP_DIN] = "DIN",
	};
	struct hynix_rr_cycle cy[HYNIX_RR_MAX_OP_CYCLES];
	int i, k = hynix_rr_op_cycles(op, cy, HYNIX_RR_MAX_OP_CYCLES);

	printf("%3u  %-14s ", n, names[op->type]);
	for (i = 0; i < k; i++) {
		switch (cy[i].type) {
		case HYNIX_RR_CY_CMD:
			printf(" CMD %02Xh", cy[i].byte);
			break;
		case HYNIX_RR_CY_ADDR:
			printf(" ADDR %02Xh", cy[i].byte);
			break;
		case HYNIX_RR_CY_DOUT:
			printf(" DOUT %02Xh", cy[i].byte);
			break;
		case HYNIX_RR_CY_DIN:
			printf(" DIN x%u", cy[i].len);
			break;
		case HYNIX_RR_CY_WAIT:
			printf(" WAIT");
			break;
		}
	}
	printf("%s\n", hynix_rr_op_allowed(op) ? "" : "   <-- NOT ALLOWED");
}

int main(int argc, char **argv)
{
	struct hynix_rr_op ops[HYNIX_RR_SET_LEVEL_OPS];
	struct hynix_rr_table t;
	unsigned int i, n, l, c;

	for (l = 0; l < HYNIX_RR_LEVELS; l++)
		for (i = 0; i < HYNIX_RR_REGS; i++)
			t.val[l][i] = (u8)(0x10 * l + i);	/* placeholders */
	if (argc > 1) {
		u8 raw[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];
		struct hynix_rr_parse_info info;
		FILE *f = fopen(argv[1], "rb");

		if (!f || fread(raw, 1, sizeof(raw), f) != sizeof(raw)) {
			fprintf(stderr, "%s: need %zu bytes\n", argv[1], sizeof(raw));
			return 2;
		}
		fclose(f);
		if (hynix_rr_parse(raw, raw + 2, &t, &info) != HYNIX_RR_TABLE_OK) {
			fprintf(stderr, "table invalid: %s (intact %02x)\n",
				hynix_rr_verdict_str(info.verdict), info.intact_mask);
			return 1;
		}
		printf("table from %s: copy %u of intact %02x\n", argv[1],
		       info.used_copy, info.intact_mask);
	} else {
		printf("level values below are placeholders (0xLR = level L, register R)\n");
	}

	printf("\n== OTP read: entry and transfer (SPEC 3.1)\n");
	for (i = 0; i < hynix_rr_otp_entry_nops; i++)
		print_op(i + 1, &hynix_rr_otp_entry_ops[i]);
	printf("\n== OTP exit, always sent (SPEC 3.2)\n");
	for (i = 0; i < hynix_rr_otp_exit_nops; i++)
		print_op(i + 1, &hynix_rr_otp_exit_ops[i]);

	for (l = 0; l < HYNIX_RR_LEVELS; l++) {
		printf("\n== Set level %u (SPEC 5)%s\n", l,
		       l ? "" : ": also the last step of the probe");
		n = hynix_rr_build_set_level(&t, l, ops);
		for (i = 0; i < n; i++)
			print_op(i + 1, &ops[i]);
	}

	printf("\n== Restore defaults (SPEC 5.2): RESET, then level 0\n");
	{
		static const struct hynix_rr_op reset = {
			.type = HYNIX_RR_OP_RESET, .cmd = HYNIX_RR_CMD_RESET,
		};
		print_op(1, &reset);
		printf("     ... then the 16 operations of level 0\n");
	}

	printf("\n== Register read-back, only with readback=1 (SPEC 7)\n");
	n = hynix_rr_build_get_regs(ops);
	for (i = 0; i < n; i++)
		print_op(i + 1, &ops[i]);

	printf("\n== Opcodes accepted by hynix_rr_exec() (SPEC 2)\n");
	for (c = 0; c < 256; c++) {
		struct hynix_rr_op op = { .cmd = (u8)c, .len = 1,
					  .page = HYNIX_RR_OTP_PAGE };
		unsigned int ty;
		int ok = 0;

		for (ty = HYNIX_RR_OP_RESET; ty <= HYNIX_RR_OP_DIN; ty++) {
			if (ty == HYNIX_RR_OP_ADDR || ty == HYNIX_RR_OP_DOUT ||
			    ty == HYNIX_RR_OP_READ_PAGE || ty == HYNIX_RR_OP_DIN)
				continue;	/* no command byte of their own */
			op.type = (u8)ty;
			ok |= hynix_rr_op_allowed(&op);
		}
		if (ok)
			printf(" %02Xh", c);
	}
	printf("  (+ 00h and 30h inside READ_PAGE of page 0x%x only)\n",
	       HYNIX_RR_OTP_PAGE);
	return 0;
}
