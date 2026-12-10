// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Unit test: OTP table parsing and validation (SPEC §4).
 * Good tables, corrupted copies, all copies bad, wrong inverses, header and
 * plausibility checks, and a randomised comparison with the vendor rule.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hynix_rr.h"
#include "hynix_model.h"
#include "testutil.h"

static u8 raw[HYNIX_RR_HDR_BYTES + HYNIX_RR_OTP_BYTES];
#define HDR	(raw)
#define OTP	(raw + HYNIX_RR_HDR_BYTES)

static u8 *copy_val(unsigned int j)
{
	return OTP + j * HYNIX_RR_COPY_BYTES;
}

static u8 *copy_inv(unsigned int j)
{
	return copy_val(j) + HYNIX_RR_SET_BYTES;
}

static void fresh(struct hynix_rr_table *ref, u8 seed)
{
	hm_example_table(ref, seed);
	hm_make_otp(raw, ref);
}

static enum hynix_rr_verdict parse(struct hynix_rr_table *t,
				   struct hynix_rr_parse_info *info)
{
	memset(t, 0xa5, sizeof(*t));
	return hynix_rr_parse(HDR, OTP, t, info);
}

static bool table_untouched(const struct hynix_rr_table *t)
{
	const u8 *p = &t->val[0][0];
	unsigned int i;

	for (i = 0; i < sizeof(*t); i++)
		if (p[i] != 0xa5)
			return false;
	return true;
}

/* The vendor rule (vendor :1042-1063): first copy with v + inv == 0xff */
static int vendor_pick(const u8 *hdr, const u8 *otp, u8 *out)
{
	int j, i, err = 0;

	if (hdr[0] != 8 || hdr[1] != 8)
		err = -1;
	for (j = 0; j < 8; j++) {
		const u8 *p = otp + 128 * j;

		for (i = 0; i < 64; i++)
			if (p[i] + p[64 + i] != 0xff)
				break;
		if (i == 64) {
			memcpy(out, p, 64);
			return err ? -1 : j;
		}
	}
	return -1;
}

static void test_good(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int l, r;

	fresh(&ref, 0x20);
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK, "good table accepted");
	CHECK(info.intact_mask == 0xff, "all 8 copies intact (mask %02x)",
	      info.intact_mask);
	CHECK(info.used_copy == 0, "copy 0 used");
	CHECK(!memcmp(&t, &ref, sizeof(t)), "table equals the source");
	for (l = 0; l < 8; l++)
		for (r = 0; r < 8; r++)
			CHECK(t.val[l][r] == OTP[8 * l + r],
			      "layout: level %u reg %u is byte %u", l, r,
			      8 * l + r);
	CHECK(info.hdr[0] == 8 && info.hdr[1] == 8, "header reported");
}

static void test_one_copy_corrupted(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int j;

	for (j = 0; j < 8; j++) {
		fresh(&ref, 0x31);
		copy_val(j)[17] ^= 0x04;		/* one bit in a value */
		CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK,
		      "value bit flip in copy %u tolerated", j);
		CHECK(info.intact_mask == (0xff & ~(1u << j)),
		      "copy %u marked bad (mask %02x)", j, info.intact_mask);
		CHECK(info.first_bad[j] == 17, "first bad byte of copy %u = 17", j);
		CHECK(info.used_copy == (j == 0 ? 1 : 0), "copy used %u",
		      info.used_copy);
		CHECK(!memcmp(&t, &ref, sizeof(t)), "table intact");

		fresh(&ref, 0x31);
		copy_inv(j)[63] ^= 0x80;		/* one bit in an inverse */
		CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK,
		      "inverse bit flip in copy %u tolerated", j);
		CHECK(info.first_bad[j] == 63, "first bad byte 63");
		CHECK(!memcmp(&t, &ref, sizeof(t)), "table intact");
	}
}

static void test_few_intact_copies(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int j;

	/* copies 6 and 7 intact: enough */
	fresh(&ref, 0x42);
	for (j = 0; j < 6; j++)
		copy_val(j)[j * 9] ^= 0x10;
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK, "two intact copies accepted");
	CHECK(info.used_copy == 6 && info.intact_mask == 0xc0 &&
	      info.nintact == 2, "copy 6 used, mask c0");
	CHECK(!memcmp(&t, &ref, sizeof(t)), "table from copy 6");

	/* only copy 7 intact: refused (the vendor would take it) */
	copy_inv(6)[40] ^= 0x02;
	CHECK(parse(&t, &info) == HYNIX_RR_TOO_FEW_COPIES,
	      "a single intact copy is refused");
	CHECK(info.nintact == 1 && info.intact_mask == 0x80, "copy 7 only");
	CHECK(table_untouched(&t), "table not written");
}

static void test_all_bad(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int j;

	fresh(&ref, 0x53);
	for (j = 0; j < 8; j++)
		copy_inv(j)[j] ^= 0x01;
	CHECK(parse(&t, &info) == HYNIX_RR_TOO_FEW_COPIES,
	      "all copies bad -> refused");
	CHECK(info.intact_mask == 0, "mask 0");
	CHECK(table_untouched(&t), "table not written on failure");

	memset(raw, 0xff, sizeof(raw));		/* erased page */
	CHECK(parse(&t, &info) == HYNIX_RR_BAD_HEADER, "erased page refused");
	memset(raw, 0x00, sizeof(raw));
	CHECK(parse(&t, &info) == HYNIX_RR_BAD_HEADER, "zero page refused");
	raw[0] = raw[1] = 8;
	CHECK(parse(&t, &info) == HYNIX_RR_TOO_FEW_COPIES,
	      "zero table with good header refused");
}

static void test_wrong_inverse(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int j, i;

	/* inverse equals the value */
	fresh(&ref, 0x64);
	for (j = 0; j < 8; j++)
		memcpy(copy_inv(j), copy_val(j), 64);
	CHECK(parse(&t, &info) == HYNIX_RR_TOO_FEW_COPIES,
	      "inverse == value refused");

	/*
	 * (v | inv) == 0xff but inv != ~v: the 2014 RFC's OR test accepts
	 * this, the vendor's sum test and this parser refuse it.
	 */
	fresh(&ref, 0x64);
	for (j = 0; j < 8; j++)
		for (i = 0; i < 64; i++)
			copy_inv(j)[i] = 0xff;
	CHECK(parse(&t, &info) == HYNIX_RR_TOO_FEW_COPIES,
	      "inverse all-FF refused (OR test would accept)");

	/* off-by-one inverse (v + inv == 0x100) */
	fresh(&ref, 0x64);
	for (j = 0; j < 8; j++)
		for (i = 0; i < 64; i++)
			copy_inv(j)[i] = (u8)(0x100 - copy_val(j)[i]);
	CHECK(parse(&t, &info) == HYNIX_RR_TOO_FEW_COPIES,
	      "two's complement instead of inverse refused");

	/* values and inverses swapped is still a valid pairing for the
	 * check, but then levels would be inverted: the copies all agree,
	 * so it is accepted. Document that the check cannot catch it. */
	fresh(&ref, 0x64);
	for (j = 0; j < 8; j++) {
		u8 tmp[64];

		memcpy(tmp, copy_val(j), 64);
		memcpy(copy_val(j), copy_inv(j), 64);
		memcpy(copy_inv(j), tmp, 64);
	}
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK,
	      "swapped halves pass the inverse check (known limit)");
}

static void test_header(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	static const u8 bad[][2] = { {8, 7}, {7, 8}, {0, 8}, {8, 0},
				     {0x80, 0x80}, {0xff, 0xff} };
	unsigned int k;

	for (k = 0; k < sizeof(bad) / sizeof(bad[0]); k++) {
		fresh(&ref, 0x75);
		raw[0] = bad[k][0];
		raw[1] = bad[k][1];
		CHECK(parse(&t, &info) == HYNIX_RR_BAD_HEADER,
		      "header %02x %02x refused", bad[k][0], bad[k][1]);
		CHECK(info.intact_mask == 0xff, "copies still reported");
		CHECK(table_untouched(&t), "table not written");
	}
}

static void test_copies_differ(void)
{
	struct hynix_rr_table ref, other, t;
	struct hynix_rr_parse_info info;
	u8 raw2[sizeof(raw)];

	fresh(&ref, 0x10);
	hm_example_table(&other, 0x11);
	hm_make_otp(raw2, &other);
	/* copy 5 is intact but carries a different table */
	memcpy(copy_val(5), raw2 + 2 + 5 * 128, 128);
	CHECK(parse(&t, &info) == HYNIX_RR_COPIES_DIFFER,
	      "two intact, different copies refused");
	CHECK(table_untouched(&t), "table not written");

	/* if the odd copy is also corrupt, the rest agree */
	copy_inv(5)[0] ^= 0x01;
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK,
	      "differing copy that fails its inverse is ignored");
	CHECK(!memcmp(&t, &ref, sizeof(t)), "majority table used");
}

static void test_flat(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int l;

	fresh(&ref, 0x22);
	for (l = 1; l < 8; l++)
		memcpy(ref.val[l], ref.val[0], 8);
	hm_make_otp(raw, &ref);
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_FLAT, "flat table refused");

	memset(&ref, 0, sizeof(ref));
	hm_make_otp(raw, &ref);
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_FLAT,
	      "all-zero table with FF inverses refused");

	fresh(&ref, 0x22);
	for (l = 1; l < 7; l++)
		memcpy(ref.val[l], ref.val[0], 8);
	hm_make_otp(raw, &ref);
	CHECK(parse(&t, &info) == HYNIX_RR_TABLE_OK,
	      "one differing level is enough");
}

static unsigned int rnd_state = 12345;

static unsigned int rnd(void)
{
	rnd_state = rnd_state * 1103515245u + 12345u;
	return rnd_state >> 8;
}

/* random bit errors: whenever we accept, the vendor rule picks the same */
static void test_random_vs_vendor(void)
{
	struct hynix_rr_table ref, t;
	struct hynix_rr_parse_info info;
	unsigned int iter, ok = 0, refused = 0, flips, k;

	for (iter = 0; iter < 20000; iter++) {
		u8 vend[64];
		int vj;
		enum hynix_rr_verdict v;

		fresh(&ref, (u8)rnd());
		flips = rnd() % 24;
		for (k = 0; k < flips; k++)
			raw[rnd() % sizeof(raw)] ^= (u8)(1u << (rnd() % 8));
		v = parse(&t, &info);
		vj = vendor_pick(HDR, OTP, vend);
		if (v == HYNIX_RR_TABLE_OK) {
			ok++;
			CHECK(vj == info.used_copy,
			      "iter %u: vendor picks copy %d, we %u", iter, vj,
			      info.used_copy);
			CHECK(!memcmp(&t, vend, 64), "iter %u: same values", iter);
			CHECK(!memcmp(&t, &ref, sizeof(t)),
			      "iter %u: accepted table is the true table", iter);
		} else {
			refused++;
			CHECK(table_untouched(&t), "iter %u: untouched", iter);
			if (v == HYNIX_RR_TOO_FEW_COPIES && info.nintact == 0)
				CHECK(vj < 0, "iter %u: vendor also finds none",
				      iter);
		}
	}
	printf("  random: %u accepted, %u refused\n", ok, refused);
	CHECK(ok > 1000 && refused > 100, "both outcomes exercised");
}

int main(void)
{
	test_good();
	test_one_copy_corrupted();
	test_few_intact_copies();
	test_all_bad();
	test_wrong_inverse();
	test_header();
	test_copies_differ();
	test_flat();
	test_random_vs_vendor();
	return test_report("test_otp_parse");
}
