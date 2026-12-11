// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Runs every scenario of eq_common.c on Allwinner's boot0 read-retry code
 * (nfc_for_boot0.c, nand_simple_for_boot0.c, compiled unmodified from the
 * vendor tree) and prints the bus trace. Each scenario runs in its own
 * process, so the vendor's globals (RetryCount, the OTP table) start from
 * their initial values every time.
 *
 * Step mapping (V = nfc_for_boot0.c, VS = nand_simple_for_boot0.c):
 *   init   NFC_ReadRetryInit(); then, entry "otp": NFC_GetDefaultParam() +
 *          NFC_SetDefaultParam() (the OTP branch of PHY_GetDefaultParam(),
 *          VS:366-367); entry "boot0": PHY_GetDefaultParam(0) as called by
 *          BOOT_AnalyzeNandSystem() (nand_scan_for_boot.c:154-155)
 *   set    NFC_ReadRetry(0, level, type) (V:1081)
 *   read   PHY_SimpleRead() -> _read_single_page(), the retry loop (VS:184-225)
 *   exit   PHY_Exit() -> PHY_SetDefaultParam() (VS:442-455)
 *
 * Copyright (C) 2026 Vicy-DE <maier_victor@web.de>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "eq_common.h"
#include "nand_type.h"
#include "nand_physic.h"
#include "nand_simple.h"

/* the vendor's globals and functions this driver uses */
extern struct __NandStorageInfo_t NandStorageInfo;
extern __u32 RetryCount[1];
__s32 PHY_ChangeMode(__u8 serial_mode);
__s32 PHY_GetDefaultParam(__u32 bank);
__s32 PHY_Exit(void);

/* H27UCG8T2ATR, vendor ID table (lib/src/scan/nand_id.c:266) */
static void vendor_setup(void)
{
	static const __u8 id[8] = { 0xad, 0xde, 0x94, 0xda, 0x74, 0xc4, 0xff, 0xff };

	memset(&NandStorageInfo, 0, sizeof(NandStorageInfo));
	NandStorageInfo.ChipCnt = 1;
	NandStorageInfo.ChipConnectInfo = 1;
	NandStorageInfo.RbCnt = 1;
	NandStorageInfo.RbConnectInfo = 1;
	NandStorageInfo.BankCntPerChip = 1;
	NandStorageInfo.DieCntPerChip = 1;
	NandStorageInfo.PlaneCntPerDie = 2;
	NandStorageInfo.SectorCntPerPage = 16;
	NandStorageInfo.PageCntPerPhyBlk = 256;
	NandStorageInfo.BlkCntPerDie = 4096;
	/* boot0 keeps only these two option bits (nand_scan_for_boot.c:34) */
	NandStorageInfo.OperationOpt = 0x0011c8 & (NAND_RANDOM | NAND_READ_RETRY);
	NandStorageInfo.FrequencePar = 40;
	NandStorageInfo.EccMode = 4;
	NandStorageInfo.ValidBlkRatio = 840;
	NandStorageInfo.ReadRetryType = 0x020708;
	NandStorageInfo.DDRType = 0;
	memcpy(NandStorageInfo.NandChipId, id, sizeof(id));

	/* nand_scan_for_boot.c:149, before read-retry init: page size, caches */
	PHY_ChangeMode(1);
}

static void run_scenario(const struct eq_scenario *sc)
{
	static struct hm_chip chip;
	static __u8 main_buf[EQ_PAGE_BYTES], oob[64];
	struct boot_physical_param op;
	__u8 dv[64];
	unsigned int i;
	int ret;

	eq_begin(sc, &chip, hm_cycle);
	vendor_setup();
	for (i = 0; i < EQ_MAX_STEPS && sc->steps[i].kind != EQ_END; i++) {
		const struct eq_step *st = &sc->steps[i];

		eq_step(i);
		switch (st->kind) {
		case EQ_INIT:
			NFC_ReadRetryInit(READ_RETRY_TYPE);
			if (sc->entry == EQ_ENTRY_BOOT0) {
				ret = PHY_GetDefaultParam(0);
			} else {
				NFC_GetDefaultParam(0, dv, READ_RETRY_TYPE);
				ret = NFC_SetDefaultParam(0, dv, READ_RETRY_TYPE);
			}
			eq_note("vendor init returned %d", ret);
			break;
		case EQ_SET:
			ret = NFC_ReadRetry(0, (__u32)st->arg, READ_RETRY_TYPE);
			eq_note("NFC_ReadRetry(%d) returned %d", st->arg, ret);
			break;
		case EQ_READ:
			memset(&op, 0, sizeof(op));
			op.chip = 0;
			op.block = st->row / PAGE_CNT_OF_PHY_BLK;
			op.page = st->row % PAGE_CNT_OF_PHY_BLK;
			op.mainbuf = main_buf;
			op.oobbuf = oob;
			ret = PHY_SimpleRead(&op);
			eq_note("PHY_SimpleRead returned %d, RetryCount %u", ret,
				RetryCount[0]);
			break;
		case EQ_EXIT:
			ret = PHY_Exit();
			eq_note("PHY_Exit returned %d", ret);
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
