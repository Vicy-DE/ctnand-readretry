#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Generate P6-hynix-h27ucg8t2atr-read-retry.patch against u-boot-2023.01.
#
# New files: drivers/mtd/nand/raw/{hynix_rr.c,hynix_rr.h} (copied from ../,
# shared with the Linux module; only the SPDX tag on line 1 is respelled
# "GPL-2.0+", U-Boot's form of GPL-2.0-or-later) and nand_hynix_rr.c (this
# dir). Small edits of existing files are made below by exact-match
# replacement; each anchor must occur exactly once, so a changed tree fails
# loudly.
#
# The patch is committed in a scratch git repository holding only the
# touched files, with the identity below, and written by git format-patch.
# It replaces the old patch in one rename, after it was written completely.
#
# Usage: uboot/mkpatch.sh [UBOOT_TREE]
#   OUT   patch to write (default: next to this script)
#   WORK  scratch directory (default: under $TMPDIR)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
RRDIR=$(cd "$HERE/.." && pwd)
TREE=${1:-$(cd "$RRDIR/../.." && pwd)/u-boot-2023.01}
WORK=${WORK:-${TMPDIR:-/tmp}/ctnand_rr-uboot-gen}
OUT=${OUT:-$HERE/P6-hynix-h27ucg8t2atr-read-retry.patch}
NAME="Vicy-DE"
EMAIL="maier_victor@web.de"

RAW=drivers/mtd/nand/raw
EDITED="$RAW/Kconfig $RAW/Makefile $RAW/nand_base.c $RAW/nand_hynix.c
	$RAW/sunxi_nand.c include/linux/mtd/rawnand.h include/nand.h board/sunxi/board.c"

rm -rf "$WORK"
mkdir -p "$WORK"
cd "$WORK"
git init -q
git config user.name "$NAME"
git config user.email "$EMAIL"
git config core.autocrlf false
for f in $EDITED; do
	mkdir -p "$(dirname "$f")"
	cp "$TREE/$f" "$f"
done
git add -A
git commit -q -m base

cp "$RRDIR/hynix_rr.c" "$RRDIR/hynix_rr.h" "$HERE/nand_hynix_rr.c" "$RAW/"
sed -i '1s/GPL-2\.0-or-later/GPL-2.0+/' "$RAW/hynix_rr.c" "$RAW/hynix_rr.h"
for f in hynix_rr.c hynix_rr.h nand_hynix_rr.c; do
	head -1 "$RAW/$f" | grep -q 'SPDX-License-Identifier: GPL-2\.0+' ||
		{ echo "$f: line 1 is not the GPL-2.0+ SPDX tag" >&2; exit 1; }
done

python3 -I - "$WORK" <<'PYEOF'
import sys, os
root = sys.argv[1]
RAW = "drivers/mtd/nand/raw"

def edit(path, old, new):
    p = os.path.join(root, path)
    s = open(p, encoding="utf-8").read()
    n = s.count(old)
    if n != 1:
        sys.exit(f"{path}: anchor found {n} times:\n{old}")
    open(p, "w", encoding="utf-8").write(s.replace(old, new))

edit(f"{RAW}/Kconfig",
"""config NAND_SUNXI_SPL_USABLE_PAGE_SIZE
	int "Allwinner NAND SPL Usable Page Size"
	default 1024

endif
""",
"""config NAND_SUNXI_SPL_USABLE_PAGE_SIZE
	int "Allwinner NAND SPL Usable Page Size"
	default 1024

endif

config NAND_HYNIX_H27UCG8T2ATR_READ_RETRY
	bool "Read-retry for the SK Hynix H27UCG8T2ATR-BC"
	default y if NAND_SUNXI
	help
	  Read the read-retry table from the OTP page of an SK Hynix
	  H27UCG8T2ATR-BC (ID ad de 94 da 74 c4, 8 GiB MLC) during NAND
	  detection. The NAND core then retries an uncorrectable page with
	  the seven other threshold sets before it gives up.
	  The table must pass its checks (header 08 08, at least two
	  intact copies with matching inverses, all intact copies equal);
	  otherwise read-retry stays off and the NAND works as before.
	  The default thresholds are written back before the kernel starts.
	  The OTP access sends FFh 36h 16h 17h 04h 19h 00h 30h 38h, no
	  program or erase command. Other chips are not affected.
	  U-Boot proper only; the SPL is unchanged. On by default with
	  NAND_SUNXI because it does nothing for any other chip.
""")

edit(f"{RAW}/Makefile",
"""obj-y += nand_timings.o

endif # not spl
""",
"""obj-y += nand_timings.o
obj-$(CONFIG_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY) += nand_hynix_rr.o hynix_rr.o

endif # not spl
""")

edit(f"{RAW}/nand_hynix.c",
"""	if (!nand_is_slc(chip))
		chip->bbt_options |= NAND_BBT_SCANLASTPAGE;
	else
		chip->bbt_options |= NAND_BBT_SCAN2NDPAGE;

	return 0;
""",
"""	if (!nand_is_slc(chip))
		chip->bbt_options |= NAND_BBT_SCANLASTPAGE;
	else
		chip->bbt_options |= NAND_BBT_SCAN2NDPAGE;

	if (CONFIG_IS_ENABLED(NAND_HYNIX_H27UCG8T2ATR_READ_RETRY))
		nand_hynix_h27ucg8t2atr_rr_init(chip);

	return 0;
""")

edit(f"{RAW}/nand_base.c",
"""		/* Check, if we cross a chip boundary */
		if (!page) {
			chipnr++;
			chip->select_chip(mtd, -1);
			chip->select_chip(mtd, chipnr);
		}
	}
	chip->select_chip(mtd, -1);

	ops->retlen = ops->len - (size_t) readlen;
	if (oob)
		ops->oobretlen = ops->ooblen - oobreadlen;

	if (ret < 0)
		return ret;

	if (ecc_fail)
		return -EBADMSG;
""",
"""		/* Check, if we cross a chip boundary */
		if (!page) {
			chipnr++;
			chip->select_chip(mtd, -1);
			chip->select_chip(mtd, chipnr);
		}
	}

	/*
	 * A read error, or a failed setup_read_retry(), ends the loop
	 * without the switch back to mode 0 above. Do it here, so that the
	 * chip never stays at a retry level.
	 */
	if (retry_mode)
		nand_setup_read_retry(mtd, 0);
	chip->select_chip(mtd, -1);

	ops->retlen = ops->len - (size_t) readlen;
	if (oob)
		ops->oobretlen = ops->ooblen - oobreadlen;

	if (ret < 0)
		return ret;

	if (ecc_fail)
		return -EBADMSG;
""")

edit(f"{RAW}/sunxi_nand.c",
"""		if (sunxi_nand->cmd_cycles--)
			cmd |= NFC_SEND_CMD1 | sunxi_nand->cmd[0];

		if (sunxi_nand->cmd_cycles--) {
			cmd |= NFC_SEND_CMD2;""",
"""		/*
		 * Compare, do not post-decrement: with no command cycle
		 * (an address-only flush) the old code sent a stale CMD2.
		 */
		if (sunxi_nand->cmd_cycles > 0)
			cmd |= NFC_SEND_CMD1 | sunxi_nand->cmd[0];

		if (sunxi_nand->cmd_cycles > 1) {
			cmd |= NFC_SEND_CMD2;""")

edit("include/linux/mtd/rawnand.h",
"""extern const struct nand_manufacturer_ops hynix_nand_manuf_ops;
""",
"""extern const struct nand_manufacturer_ops hynix_nand_manuf_ops;
/* nand_hynix_rr.c: read-retry for the SK Hynix H27UCG8T2ATR-BC */
int nand_hynix_h27ucg8t2atr_rr_init(struct nand_chip *chip);
""")

edit("include/nand.h",
"""#include <config.h>
""",
"""#include <config.h>
""")
p = os.path.join(root, "include/nand.h")
s = open(p, encoding="utf-8").read()
anchor = "\n#endif"
i = s.rfind(anchor)
if i < 0:
    sys.exit("include/nand.h: no final #endif")
s = s[:i] + """
/* Write the default read-retry level (H27UCG8T2ATR) before an OS starts */
#if CONFIG_IS_ENABLED(NAND_HYNIX_H27UCG8T2ATR_READ_RETRY)
void nand_hynix_rr_quiesce(void);
#else
static inline void nand_hynix_rr_quiesce(void) {}
#endif
""" + s[i:]
open(p, "w", encoding="utf-8").write(s)

p = os.path.join(root, "board/sunxi/board.c")
s = open(p, encoding="utf-8").read()
s = s.rstrip("\n") + """

#if CONFIG_IS_ENABLED(NAND_HYNIX_H27UCG8T2ATR_READ_RETRY)
/* bootm calls this right before the kernel: default NAND read thresholds */
void board_quiesce_devices(void)
{
	nand_hynix_rr_quiesce();
}
#endif
"""
open(p, "w", encoding="utf-8").write(s)
PYEOF

git add -A
GIT_AUTHOR_DATE="$(date -R)" GIT_COMMITTER_DATE="$(date -R)" git commit -q -F - <<'MSG'
mtd: rawnand: add read-retry for the SK Hynix H27UCG8T2ATR-BC

The H27UCG8T2ATR-BC (ID ad de 94 da 74 c4, 8 GiB MLC, used on the
Cubietruck) keeps eight sets of read thresholds in an OTP page. Neither
U-Boot nor Linux used them, so a page with more bit errors than BCH 40
bit/1 KiB can correct was lost, although shifted thresholds would still
read it.

- hynix_rr.c, hynix_rr.h: the chip's identity, the command sequences as
  data, the OTP table parser and validator (header 08 08, inverse
  copies, at least two agreeing copies) and the level tracking. Shared
  with the Linux module ctnand_rr.
- nand_hynix_rr.c: from hynix_nand_init(), for this chip ID and model
  with NAND_NEED_SCRAMBLING only: read and validate the table, write
  level 0, install setup_read_retry with 8 levels. On any failure the
  NAND works as before, without read-retry.
- nand_base.c: nand_do_read_ops() also returns to mode 0 when the loop
  ends on an error, so the chip never stays at a retry level.
- sunxi_nand.c: an address-only flush in sunxi_nfc_cmd_ctrl() sent a
  stale CMD2 (post-decrement of a zero count). The OTP entry needs one.
- board/sunxi: board_quiesce_devices() writes level 0 before the kernel
  starts.

Commands sent: FFh, 36h, 16h, 17h, 04h, 19h, 00h, 30h, 38h; no program
or erase command.
MSG

git format-patch -1 --stdout --no-signature >"$OUT.new.$$"
mv "$OUT.new.$$" "$OUT"
echo "wrote $OUT"
git show --stat --format='%an <%ae>%n%s' HEAD | sed 's/^/  /'
