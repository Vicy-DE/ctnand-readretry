#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Generate P17-spl-hynix-h27ucg8t2atr-read-retry.patch: the SPL part of the
# read-retry support, against u-boot-2023.01 with P6 applied.
#
# New file: drivers/mtd/nand/raw/sunxi_nand_spl_hynix_rr.c (this dir), which
# sunxi_nand_spl.c includes. Small edits of existing files by exact-match
# replacement, as in mkpatch.sh; each anchor must occur exactly once. The
# anchors in sunxi_nand_spl.c are not touched by the ctnand base series
# (P14 changes nand_read_buffer() further down, the SPL recovery patch the
# start of nand_init() and nand_spl_load_image()), so the patch applies on
# top of that series too.
#
# The patch is committed in a scratch git repository holding only the
# touched files (P6 applied and committed first), with the identity below,
# and written by git format-patch. P6 itself is not regenerated.
#
# The patch keeps the date of the one it replaces, so that unchanged sources
# give the same bytes again; DATE=now (or any date git accepts) sets it.
#
# Usage: uboot/mkpatch-spl.sh [UBOOT_TREE]
#   OUT   patch to write (default: next to this script)
#   DATE  date of the patch (default: that of $OUT if it exists, else now)
#   P6    P6 patch (default: next to this script)
#   WORK  scratch directory (default: under $TMPDIR)
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
RRDIR=$(cd "$HERE/.." && pwd)
TREE=${1:-$(cd "$RRDIR/../.." && pwd)/u-boot-2023.01}
WORK=${WORK:-${TMPDIR:-/tmp}/ctnand_rr-uboot-spl-gen}
OUT=${OUT:-$HERE/P17-spl-hynix-h27ucg8t2atr-read-retry.patch}
P6=${P6:-$HERE/P6-hynix-h27ucg8t2atr-read-retry.patch}
NAME="Vicy-DE"
EMAIL="maier_victor@web.de"
DATE=${DATE:-$(sed -n '1,/^$/s/^Date: //p' "$OUT" 2>/dev/null || true)}
if [ -z "$DATE" ] || [ "$DATE" = now ]; then DATE=$(date -R); fi

RAW=drivers/mtd/nand/raw
# every file P6 touches, so that it applies, and the SPL driver
P6FILES="$RAW/Kconfig $RAW/Makefile $RAW/nand_base.c $RAW/nand_hynix.c
	$RAW/sunxi_nand.c include/linux/mtd/rawnand.h include/nand.h board/sunxi/board.c"
EDITED="$P6FILES $RAW/sunxi_nand_spl.c"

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
git apply --index "$P6"
git commit -q -m P6

cp "$HERE/sunxi_nand_spl_hynix_rr.c" "$RAW/"
head -1 "$RAW/sunxi_nand_spl_hynix_rr.c" | grep -q 'SPDX-License-Identifier: GPL-2\.0+' ||
	{ echo "sunxi_nand_spl_hynix_rr.c: line 1 is not the GPL-2.0+ SPDX tag" >&2; exit 1; }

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
"""	  U-Boot proper only; the SPL is unchanged. On by default with
	  NAND_SUNXI because it does nothing for any other chip.
""",
"""	  U-Boot proper; SPL_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY is the
	  SPL part. On by default with NAND_SUNXI because it does nothing
	  for any other chip.

config SPL_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY
	bool "Default read level and read-retry for the H27UCG8T2ATR-BC in the SPL"
	depends on SPL_NAND_SUPPORT && NAND_SUNXI
	depends on NAND_HYNIX_H27UCG8T2ATR_READ_RETRY
	default y
	help
	  The H27UCG8T2ATR-BC keeps its read-retry registers through a
	  warm reset (watchdog, reset pin, RESET). A reset while Linux or
	  U-Boot reads at a retry level leaves the chip there, and the SPL
	  may then not read U-Boot. With this option the sunxi SPL reads
	  the OTP table at NAND init, as U-Boot does, writes the default
	  level (level 0) before it reads U-Boot, and reads a page that
	  ECC cannot correct again at the seven other levels, restoring
	  level 0 after that. For another chip nothing more is sent and the
	  SPL reads as without this option; with a table that fails its
	  checks no level is written (the OTP access leaves CCh = 4Dh, as in
	  U-Boot proper). About 1 KiB of SPL code.
""")

edit(f"{RAW}/Makefile",
"""obj-$(CONFIG_NAND_SUNXI) += sunxi_nand_spl.o
""",
"""obj-$(CONFIG_NAND_SUNXI) += sunxi_nand_spl.o
obj-$(CONFIG_SPL_NAND_HYNIX_H27UCG8T2ATR_READ_RETRY) += hynix_rr.o
""")

spl = f"{RAW}/sunxi_nand_spl.c"
edit(spl,
"""	bool randomize;
	bool valid;
};
""",
"""	bool randomize;
	bool valid;
};

/* sunxi_nand_spl_hynix_rr.c: read-retry of the SK Hynix H27UCG8T2ATR-BC */
#if CONFIG_IS_ENABLED(NAND_HYNIX_H27UCG8T2ATR_READ_RETRY)
static void hrr_spl_init(void);
static int hrr_spl_retry(const struct nfc_config *conf, u32 offs, void *dest);
#else
static inline void hrr_spl_init(void) {}
static inline int hrr_spl_retry(const struct nfc_config *conf, u32 offs,
				void *dest)
{
	return -EIO;
}
#endif
""")

edit(spl,
"""	/* reset NAND */
	nand_exec_cmd(NFC_SEND_CMD1 | NFC_WAIT_FLAG | NAND_CMD_RESET);
}
""",
"""	/* reset NAND */
	nand_exec_cmd(NFC_SEND_CMD1 | NFC_WAIT_FLAG | NAND_CMD_RESET);
	/* the chip may still be at a read-retry level: back to level 0 */
	hrr_spl_init();
}
""")

edit(spl,
"""		ret = nand_read_page(conf, offs, dest, conf->page_size);
		/*
		 * The ->nseeds value should be equal to the number of pages
""",
"""		ret = nand_read_page(conf, offs, dest, conf->page_size);
		if (ret < 0)
			ret = hrr_spl_retry(conf, offs, dest);
		/*
		 * The ->nseeds value should be equal to the number of pages
""")

p = os.path.join(root, spl)
s = open(p, encoding="utf-8").read().rstrip("\n")
s += """

#if CONFIG_IS_ENABLED(NAND_HYNIX_H27UCG8T2ATR_READ_RETRY)
#include "sunxi_nand_spl_hynix_rr.c"
#endif
"""
open(p, "w", encoding="utf-8").write(s)
PYEOF

git add -A
GIT_AUTHOR_DATE="$DATE" GIT_COMMITTER_DATE="$DATE" git commit -q -F - <<'MSG'
mtd: rawnand: sunxi_spl: default read level for the H27UCG8T2ATR-BC

The SK Hynix H27UCG8T2ATR-BC keeps its eight read-retry registers through
every warm reset: watchdog, reset pin and RESET (FFh); only a power cycle
restores them. A reset while Linux or U-Boot reads at a retry level leaves
the chip there. At some levels the boot ROM still loads the SPL, but the
SPL cannot read either U-Boot copy and stops (seen at level 1 on a
Cubietruck); a power cycle or a U-Boot loaded over FEL was the only way
out.

At NAND init, after the reset, the SPL now does what U-Boot proper does
at NAND detection (P6) for this chip ID only: read the OTP table (up to
five attempts), validate it with hynix_rr_parse() (header 08 08, at least
two intact copies, all intact copies equal, not flat), write level 0 and
read one page, so that the reads after it use level 0. A page that ECC
cannot correct is read again at levels 1 to 7 until one decodes, then
level 0 is restored (RESET, then level 0), so worn pages of a U-Boot copy
can still be read. If none decodes, the page is loaded once more at level
0 and the existing handling (seed period check) runs as before.

For another chip nothing is sent after READ ID, and the SPL reads as
before. With a table that fails its checks no level is written; the OTP
access leaves CCh = 4Dh and FFh = 40h, as P6 does at every boot. The
commands are FFh, 90h, 36h, 16h, 17h, 04h, 19h, 00h, 30h and 38h; no
program or erase command. The table buffer lives in the SPL's BSS (DRAM).
About 1 KiB of SPL code.
MSG

git format-patch -1 --stdout --no-signature >"$OUT.new.$$"
mv "$OUT.new.$$" "$OUT"
echo "wrote $OUT"
git show --stat --format='%an <%ae>%n%s' HEAD | sed 's/^/  /'
