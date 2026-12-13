// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Test of uboot/sunxi_nand_spl_hynix_rr.c (U-Boot patch P17, the SPL part)
 * in userspace. The file is included, as sunxi_nand_spl.c includes it, into
 * a transcription of what it uses from that driver (U-Boot 2023.01,
 * drivers/mtd/nand/raw/sunxi_nand_spl.c): the register and command bits,
 * nand_exec_cmd() and nand_load_page(). Each NFC command word goes through
 * the NFC model (sunxi_nfc_model.c) to the chip's bus model (hynix_model.c).
 * nand_read_page() is a stand-in: a page decodes when the chip applied a
 * level in the page's good-level mask at its last array read.
 *
 * The ctnand U-Boot repository runs the real driver with this file on a
 * register-level controller model with ECC (tests/spl-rr); this test holds
 * the bus sequences to SPEC §3, §5 and to P6's, cycle by cycle.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hynix_rr.h"
#include "hynix_model.h"
#include "sunxi_nfc_model.h"
#include "testutil.h"

/* --- sunxi_nand_spl.c, transcribed --------------------------------------- */

#define SUNXI_NFC_BASE			0x01c03000u
#define NFC_ST				0x00000004
#define NFC_ADDR_LOW			0x00000014
#define NFC_ADDR_HIGH			0x00000018
#define NFC_CNT				0x00000020
#define NFC_CMD				0x00000024
#define NFC_RCMD_SET			0x00000028
#define NFC_ECC_CTL			0x00000034
#define NFC_RAM0_BASE			0x00000400
#define NFC_ADDR_NUM_OFFSET		16
#define NFC_SEND_ADDR			(1 << 19)
#define NFC_ACCESS_DIR			(1 << 20)
#define NFC_DATA_TRANS			(1 << 21)
#define NFC_SEND_CMD1			(1 << 22)
#define NFC_WAIT_FLAG			(1 << 23)
#define NFC_SEND_CMD2			(1 << 24)
#define NFC_DATA_SWAP_METHOD		(1 << 26)
#define NFC_RAW_CMD			(0 << 30)
#define NFC_ST_CMD_INT_FLAG		(1 << 1)
#define NFC_ST_CMD_FIFO_STAT		(1 << 3)
#define NFC_READ_CMD_OFFSET		0
#define NFC_RANDOM_READ_CMD0_OFFSET	8
#define NFC_RANDOM_READ_CMD1_OFFSET	16
#define NFC_CMD_RNDOUTSTART		0xE0
#define NFC_CMD_RNDOUT			0x05
#define NFC_CMD_READSTART		0x30
#define NAND_CMD_READID			0x90
#define DEFAULT_TIMEOUT_US		100000
#define ARRAY_SIZE(a)			(sizeof(a) / sizeof((a)[0]))

struct nfc_config {
	int page_size;
	int ecc_strength;
	int ecc_size;
	int addr_cycles;
	int nseeds;
	bool randomize;
	bool valid;
};

/* --- the controller: registers, RAM0, a command runs on the bus model ----- */

static struct hm_chip chip;
static struct hynix_rr_table table;
static u32 reg[0x100 / 4];
static u8 ram0[1024];
static unsigned int ncmds;	/* NFC commands written */
static unsigned int hang_cmd;	/* this command (1-based) never completes */
static bool stuck;		/* chip ignores everything until FFh */
static bool quiet = true;

static void run_cmd(u32 cmd)
{
	u32 addrs[2] = { reg[NFC_ADDR_LOW / 4], reg[NFC_ADDR_HIGH / 4] };
	u32 cnt = (cmd & NFC_DATA_TRANS) ? reg[NFC_CNT / 4] : 0;
	u8 in[1024];

	ncmds++;
	CHECK(cnt <= sizeof(ram0), "transfer of %u bytes", cnt);
	if (stuck) {
		/*
		 * Caught by a reset in the middle of an operation: address
		 * cycles are not taken until FFh; READ ID gives the first
		 * byte again and again (ad ad ad .., as on board #1).
		 */
		if ((cmd & NFC_SEND_CMD1) && (cmd & 0xff) == 0xff)
			stuck = false;
		else if (!(cmd & NFC_ACCESS_DIR) && (cmd & NFC_DATA_TRANS))
			memset(ram0, chip.id[0], cnt);
		if (stuck)
			goto done;
	}
	snfc_run(&chip, cmd, reg[NFC_RCMD_SET / 4] & 0xff, addrs, cnt, ram0, in);
	if ((cmd & NFC_DATA_TRANS) && !(cmd & NFC_ACCESS_DIR))
		memcpy(ram0, in, cnt);
done:
	if (ncmds != hang_cmd)
		reg[NFC_ST / 4] |= NFC_ST_CMD_INT_FLAG;
}

static void writel(u32 val, uintptr_t addr)
{
	u32 off = addr - SUNXI_NFC_BASE;

	if (off >= NFC_RAM0_BASE) {
		memcpy(ram0 + off - NFC_RAM0_BASE, &val, 4);
		return;
	}
	if (off == NFC_ST) {
		reg[off / 4] &= ~val;
		return;
	}
	reg[off / 4] = val;
	if (off == NFC_CMD)
		run_cmd(val);
}

static u32 readl(uintptr_t addr)
{
	return reg[(addr - SUNXI_NFC_BASE) / 4];
}

#define memcpy_fromio(d, s, n)	memcpy((d), ram0 + (s) - SUNXI_NFC_BASE - \
				       NFC_RAM0_BASE, (n))
#define udelay(us)		do { } while (0)
#define printf(...)		(quiet ? 0 : printf(__VA_ARGS__))
#define puts(s)			(quiet ? 0 : fputs((s), stdout))

static int check_value_inner(int offset, int expected_bits,
			     int timeout_us, int negation)
{
	do {
		int val = readl(offset) & expected_bits;
		if (negation ? !val : val)
			return 1;
		udelay(1);
	} while (--timeout_us);

	return 0;
}

static int nand_exec_cmd(u32 cmd)
{
	if (!check_value_inner(SUNXI_NFC_BASE + NFC_ST, NFC_ST_CMD_FIFO_STAT,
			       DEFAULT_TIMEOUT_US, 1))
		return -ETIMEDOUT;
	writel(NFC_ST_CMD_INT_FLAG, SUNXI_NFC_BASE + NFC_ST);
	writel(cmd, SUNXI_NFC_BASE + NFC_CMD);
	if (!check_value_inner(SUNXI_NFC_BASE + NFC_ST, NFC_ST_CMD_INT_FLAG,
			       DEFAULT_TIMEOUT_US, 0))
		return -ETIMEDOUT;
	return 0;
}

static int nand_load_page(const struct nfc_config *conf, u32 offs)
{
	int page = offs / conf->page_size;

	writel((NFC_CMD_RNDOUTSTART << NFC_RANDOM_READ_CMD1_OFFSET) |
	       (NFC_CMD_RNDOUT << NFC_RANDOM_READ_CMD0_OFFSET) |
	       (NFC_CMD_READSTART << NFC_READ_CMD_OFFSET),
	       SUNXI_NFC_BASE + NFC_RCMD_SET);
	writel(((page & 0xFFFF) << 16), SUNXI_NFC_BASE + NFC_ADDR_LOW);
	writel((page >> 16) & 0xFF, SUNXI_NFC_BASE + NFC_ADDR_HIGH);

	return nand_exec_cmd(NFC_SEND_CMD1 | NFC_SEND_CMD2 | NFC_RAW_CMD |
			     NFC_SEND_ADDR | NFC_WAIT_FLAG |
			     ((conf->addr_cycles - 1) << NFC_ADDR_NUM_OFFSET));
}

/* stand-in: the page decodes if the level in use is in good_mask */
static u8 good_mask;
static unsigned int page_reads;

static int applied_level(void)
{
	int l, i;

	for (l = 0; l < HYNIX_RR_LEVELS; l++) {
		for (i = 0; i < HYNIX_RR_REGS; i++)
			if (chip.applied[hynix_rr_reg_addr[i]] != table.val[l][i])
				break;
		if (i == HYNIX_RR_REGS)
			return l;
	}
	return -1;
}

static int nand_read_page(const struct nfc_config *conf, u32 offs,
			  void *dest, int len)
{
	int l = applied_level();

	(void)conf; (void)offs; (void)dest; (void)len;
	page_reads++;
	return l >= 0 && (good_mask & (1u << l)) ? 0 : -EIO;
}

#include "../uboot/sunxi_nand_spl_hynix_rr.c"

#undef printf
#undef puts

/* --- references ---------------------------------------------------------- */

static const u8 good_id[8] = { 0xad, 0xde, 0x94, 0xda, 0x74, 0xc4, 0, 0 };
static const struct nfc_config conf = {
	.page_size = 8192, .ecc_strength = 4, .ecc_size = 1024,
	.addr_cycles = 5, .nseeds = 128, .randomize = true, .valid = true,
};

struct trace {
	struct hynix_rr_cycle cy[HM_LOG_MAX];
	unsigned int n;
};

static void add_op(struct trace *t, const struct hynix_rr_op *op)
{
	int n = hynix_rr_op_cycles(op, t->cy + t->n, HM_LOG_MAX - t->n);

	CHECK(n > 0, "reference op");
	if (n > 0)
		t->n += n;
}

static void add_ops(struct trace *t, const struct hynix_rr_op *ops,
		    unsigned int n)
{
	while (n--)
		add_op(t, ops++);
}

static void add_cycle(struct trace *t, u8 type, u8 byte, u16 len)
{
	t->cy[t->n++] = (struct hynix_rr_cycle){ .type = type, .byte = byte,
						 .len = len };
}

static void add_read_id(struct trace *t)
{
	add_cycle(t, HYNIX_RR_CY_CMD, 0x90, 0);
	add_cycle(t, HYNIX_RR_CY_ADDR, 0x00, 0);
	add_cycle(t, HYNIX_RR_CY_DIN, 0, 6);
}

/* SPEC §3: one OTP read as hynix_rr_read_otp() sends it */
static void add_otp_read(struct trace *t)
{
	add_ops(t, hynix_rr_otp_entry_ops, hynix_rr_otp_entry_nops);
	add_ops(t, hynix_rr_otp_exit_ops, hynix_rr_otp_exit_nops);
}

static void add_level(struct trace *t, unsigned int level, bool restore)
{
	struct hynix_rr_op ops[HYNIX_RR_SET_LEVEL_OPS];

	if (restore)
		add_op(t, &hynix_rr_reset_op);
	add_ops(t, ops, hynix_rr_build_set_level(&table, level, ops));
}

/* the settle read of SPEC §5.3, §5.5: READ PAGE of row 0x200, 2 bytes */
static void add_settle(struct trace *t)
{
	static const struct hynix_rr_op settle = {
		.type = HYNIX_RR_OP_READ_PAGE, .page = HYNIX_RR_OTP_PAGE,
		.len = HYNIX_RR_HDR_BYTES,
	};

	add_op(t, &settle);
}

/* a page load of nand_load_page(): 00h, 5 address cycles, 30h, wait */
static void add_load(struct trace *t, u32 page)
{
	unsigned int i;

	add_cycle(t, HYNIX_RR_CY_CMD, 0x00, 0);
	add_cycle(t, HYNIX_RR_CY_ADDR, 0, 0);
	add_cycle(t, HYNIX_RR_CY_ADDR, 0, 0);
	for (i = 0; i < 3; i++)
		add_cycle(t, HYNIX_RR_CY_ADDR, (page >> (8 * i)) & 0xff, 0);
	add_cycle(t, HYNIX_RR_CY_CMD, 0x30, 0);
	add_cycle(t, HYNIX_RR_CY_WAIT, 0, 0);
}

static bool same_trace(const struct trace *t, unsigned int from, const char *what)
{
	unsigned int i;
	char a[HM_CYCLE_STR_MAX], b[HM_CYCLE_STR_MAX];

	for (i = 0; i < t->n && from + i < chip.ncycles; i++) {
		const struct hynix_rr_cycle *x = &chip.log[from + i], *y = &t->cy[i];

		if (x->type != y->type || x->byte != y->byte || x->len != y->len) {
			hm_cycle_str(x, a, sizeof(a));
			hm_cycle_str(y, b, sizeof(b));
			CHECK(0, "%s: cycle %u is \"%s\", expected \"%s\"", what,
			      i, a, b);
			return false;
		}
	}
	CHECK(chip.ncycles - from == t->n, "%s: %u cycles, expected %u", what,
	      chip.ncycles - from, t->n);
	return chip.ncycles - from == t->n;
}

/* only opcodes of SPEC §2, plus READ ID (SPEC §5.5) */
static void check_opcodes(const char *what)
{
	static const u8 ok[] = { 0xff, 0x90, 0x36, 0x16, 0x17, 0x04, 0x19, 0x00,
				 0x30, 0x38 };
	unsigned int i, j;

	for (i = 0; i < chip.ncycles && i < HM_LOG_MAX; i++) {
		if (chip.log[i].type != HYNIX_RR_CY_CMD)
			continue;
		for (j = 0; j < sizeof(ok) && chip.log[i].byte != ok[j]; j++)
			;
		CHECK(j < sizeof(ok), "%s: opcode %02x", what, chip.log[i].byte);
	}
	CHECK(chip.program_erase == 0, "%s: no program or erase", what);
}

/* a chip with a valid table at @level, the controller idle */
static void setup(const u8 *id, int level, bool corrupt)
{
	u8 otp[HYNIX_RR_RAW_BYTES];

	hm_example_table(&table, 0x40);
	hm_make_otp(otp, &table);
	if (corrupt)
		for (unsigned int j = 0; j < HYNIX_RR_COPIES; j++)
			otp[HYNIX_RR_HDR_BYTES + j * HYNIX_RR_COPY_BYTES + 70] ^= 0x10;
	hm_init(&chip, otp, table.val[level]);
	chip.allow_generic = true;	/* READ ID */
	chip.latch_on_read = true;
	memcpy(chip.id, id, sizeof(chip.id));
	memset(reg, 0, sizeof(reg));
	ncmds = 0;
	hang_cmd = 0;
	stuck = false;
	good_mask = 0;
	page_reads = 0;
	memset(&hrr_spl, 0, sizeof(hrr_spl));
}

/* --- tests ----------------------------------------------------------------- */

/* the SPL restores level 0 from every level, with P6's sequence */
static void test_init_every_level(void)
{
	struct trace t;
	int l;

	for (l = 0; l < HYNIX_RR_LEVELS; l++) {
		setup(good_id, l, false);
		CHECK(applied_level() == l, "level %d before", l);
		hrr_spl_init();
		CHECK(hrr_spl.ok, "level %d: read-retry on", l);
		CHECK(hm_level(&chip, &table) == 0 && applied_level() == 0,
		      "level %d: level 0 written and in use", l);
		CHECK(chip.violations == 0, "level %d: clean bus (%s)", l,
		      chip.last_violation);
		CHECK(chip.otp_reads == 1 && chip.otp_exits == 1,
		      "level %d: one OTP read", l);
		t.n = 0;
		add_read_id(&t);
		add_otp_read(&t);
		add_level(&t, 0, false);
		add_settle(&t);
		same_trace(&t, 0, "init");
		check_opcodes("init");
	}
}

/* P6's hynix_rr_init_chip() on the same chip sends the same OTP read and
 * level 0 (SPEC §3, §5.1); the SPL adds READ ID before and a read after */
static int p6_exec(void *ctx, const struct hynix_rr_op *op, u8 *buf)
{
	return hm_exec_op(ctx, op, buf);
}

static void test_same_as_p6(void)
{
	static struct hm_chip p6chip;
	struct hynix_rr_table t6;
	struct hynix_rr_probe res;
	u8 raw[HYNIX_RR_RAW_BYTES];
	struct hynix_rr_io io = { .exec = p6_exec, .ctx = &p6chip };
	unsigned int i, ok = 1;

	setup(good_id, 3, false);
	p6chip = chip;
	hrr_spl_init();
	CHECK(hynix_rr_init_chip(&io, raw, raw + 2, &t6, &res) == 0, "P6 init");
	CHECK(chip.ncycles == 3 + p6chip.ncycles + 9,
	      "SPL = READ ID + P6 + settle read (%u, %u)", chip.ncycles,
	      p6chip.ncycles);
	for (i = 0; i < p6chip.ncycles; i++)
		if (memcmp(&chip.log[3 + i], &p6chip.log[i], sizeof(chip.log[0])))
			ok = 0;
	CHECK(ok, "P6's cycles, in order");
	CHECK(!memcmp(&t6, &hrr_spl.t, sizeof(t6)), "same table");
}

static void test_other_chips(void)
{
	static const u8 ids[][8] = {
		{ 0xad, 0xde, 0x14, 0xa7, 0x42, 0x4a },	/* other Hynix */
		{ 0xad, 0xde, 0x94, 0xda, 0x74, 0xc5 },	/* last byte differs */
		{ 0xec, 0xd7, 0x94, 0x7a, 0x54, 0xc3 },	/* Samsung */
		{ 0xff, 0xff, 0xff, 0xff, 0xff, 0xff },	/* no chip */
	};
	struct trace t = { .n = 0 };
	unsigned int i;

	add_read_id(&t);
	for (i = 0; i < ARRAY_SIZE(ids); i++) {
		setup(ids[i], 0, false);
		hrr_spl_init();
		CHECK(!hrr_spl.ok, "id %u: off", i);
		same_trace(&t, 0, "other chip: READ ID only");
		CHECK(hrr_spl_retry(&conf, 0x800000, NULL) == -EIO &&
		      chip.ncycles == 3, "other chip: no retry, nothing sent");
	}
}

static void test_invalid_tables(void)
{
	struct trace t = { .n = 0 };
	int i;

	setup(good_id, 2, true);
	hrr_spl_init();
	CHECK(!hrr_spl.ok, "corrupt OTP: off");
	CHECK(chip.otp_reads == 5 && chip.otp_exits == 5 && chip.commits == 5,
	      "corrupt OTP: 5 attempts, each with exit, no level written");
	CHECK(applied_level() == 2, "corrupt OTP: the chip keeps its level");
	add_read_id(&t);
	for (i = 0; i < 5; i++)
		add_otp_read(&t);
	same_trace(&t, 0, "corrupt OTP");
	check_opcodes("corrupt OTP");
}

/*
 * A command that never completes, at every position of the init: the
 * attempt ends there, its exit sequence is still sent, the next attempt
 * starts with FFh; no level is written after a failed OTP read, and
 * read-retry stays off unless a later attempt and the level write
 * succeeded. Bounded: at most 5 attempts.
 */
static void test_bus_errors(void)
{
	unsigned int k, total;

	setup(good_id, 0, false);
	hrr_spl_init();
	total = ncmds;
	for (k = 1; k <= total; k++) {
		setup(good_id, 4, false);
		hang_cmd = k;
		hrr_spl_init();
		CHECK(chip.program_erase == 0, "hang at %u: no program/erase", k);
		CHECK(chip.otp_reads <= 5, "hang at %u: at most 5 OTP reads", k);
		if (hrr_spl.ok)
			CHECK(hm_level(&chip, &table) == 0 &&
			      applied_level() == 0,
			      "hang at %u: on only with level 0 in use", k);
		if (k == 1)
			CHECK(!hrr_spl.ok && chip.ncycles == 3,
			      "hang in READ ID: nothing more sent");
		if (k > 1 && chip.otp_reads)
			CHECK(chip.otp_exits >= 1,
			      "hang at %u: OTP mode left (%u exits)", k,
			      chip.otp_exits);
		/*
		 * A hang in the first attempt (commands 2-13: 10 entry, 2
		 * exit operations): the operations up to the hung one, the
		 * whole exit, a second attempt, level 0, the settle read.
		 */
		if (k >= 2 && k <= 13) {
			struct trace t = { .n = 0 };
			unsigned int j = k - 1;

			add_read_id(&t);
			add_ops(&t, hynix_rr_otp_entry_ops,
				j < hynix_rr_otp_entry_nops ? j :
				hynix_rr_otp_entry_nops);
			add_ops(&t, hynix_rr_otp_exit_ops, hynix_rr_otp_exit_nops);
			add_otp_read(&t);
			add_level(&t, 0, false);
			add_settle(&t);
			same_trace(&t, 0, "hang in attempt 1");
			CHECK(hrr_spl.ok && chip.otp_exits == 2,
			      "hang at %u: second attempt, on", k);
		}
	}
}

/* a chip caught in the middle of an operation takes nothing until FFh */
static void test_stuck_chip(void)
{
	setup(good_id, 2, false);
	stuck = true;
	hrr_spl_init();
	CHECK(!hrr_spl.ok && chip.ncycles == 0,
	      "stuck chip without FFh: ID ad ad .., nothing sent to it");
	CHECK(applied_level() == 2, "stuck chip: level unchanged");

	/* nand_init() sends FFh first: then the init works */
	setup(good_id, 2, false);
	stuck = true;
	CHECK(nand_exec_cmd(NFC_SEND_CMD1 | NFC_WAIT_FLAG | 0xff) == 0 && !stuck,
	      "FFh ends the stuck state");
	hrr_spl_init();
	CHECK(hrr_spl.ok && applied_level() == 0, "after FFh: level 0");
}

/* a page that decodes at level @good only (or none) */
static void test_retry(void)
{
	struct trace t;
	unsigned int from;
	int good, l, ret;

	for (good = 1; good <= HYNIX_RR_LEVELS; good++) {
		setup(good_id, 0, false);
		hrr_spl_init();
		good_mask = good < HYNIX_RR_LEVELS ? 1u << good : 0;
		from = chip.ncycles;
		ret = hrr_spl_retry(&conf, 0x800000, NULL);
		t.n = 0;
		for (l = 1; l <= (good < HYNIX_RR_LEVELS ? good : 7); l++) {
			add_level(&t, l, false);
			add_load(&t, 0x800000 / 8192);
		}
		add_level(&t, 0, true);
		if (good == HYNIX_RR_LEVELS) {
			CHECK(ret == -EIO && page_reads == 7,
			      "no level decodes: -EIO after 7 reads");
			add_load(&t, 0x800000 / 8192);
		} else {
			CHECK(ret == 0 && page_reads == (unsigned int)good,
			      "decodes at level %d: read there", good);
		}
		same_trace(&t, from, "retry");
		CHECK(hm_level(&chip, &table) == 0 && hrr_spl.ok,
		      "after the retry (good %d): level 0 restored", good);
		if (good == HYNIX_RR_LEVELS)
			CHECK(applied_level() == 0,
			      "after a failed retry: the page read at level 0");
		CHECK(chip.violations == 0, "retry: clean bus (%s)",
		      chip.last_violation);
		check_opcodes("retry");
	}
}

/* a level write that fails: the loop ends, the restore starts with FFh */
static void test_retry_write_error(void)
{
	unsigned int base;
	int ret;

	setup(good_id, 0, false);
	hrr_spl_init();
	good_mask = 1u << 5;
	base = ncmds;
	hang_cmd = base + 2 * 8 + 1 + 5;	/* inside the level-2 write */
	ret = hrr_spl_retry(&conf, 0x800000, NULL);
	CHECK(ret == -EIO, "write error: page not read (%d)", ret);
	CHECK(hm_level(&chip, &table) == 0, "write error: level 0 restored");
	CHECK(hrr_spl.ok, "write error: restore succeeded, still on");
	CHECK(chip.violations == 0, "write error: clean bus (%s)",
	      chip.last_violation);
}

int main(int argc, char **argv)
{
	quiet = !(argc > 1 && !strcmp(argv[1], "-v"));
	test_init_every_level();
	test_same_as_p6();
	test_other_chips();
	test_invalid_tables();
	test_bus_errors();
	test_stuck_chip();
	test_retry();
	test_retry_write_error();
	return test_report("test_spl_glue");
}
