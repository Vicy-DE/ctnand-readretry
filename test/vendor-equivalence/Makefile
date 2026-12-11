# SPDX-License-Identifier: GPL-2.0-or-later
#
# Vendor-equivalence test: the Allwinner boot0 read-retry code (mode 2,
# H27UCG8T2ATR) and the new code (hynix_rr.c, core and U-Boot glue) run the
# same scenarios on the same chip model; compare.py compares the bus traces.
#
#   make              same as make check
#   make check        the single entry point: build, run, compare (table of
#                     PASS / DOCUMENTED-DIFF / UNDOCUMENTED-DIFF per scenario,
#                     full report in build/report.txt), then the comparator's
#                     self-test. Fails on any UNDOCUMENTED-DIFF and on any
#                     mutation the self-test misses (STRICT=0: report
#                     undocumented differences without failing)
#   make compare      only the comparison
#   make selftest     only the self-test
#   make report       check, then copy the report to report.txt (committed)
#   make clean        remove build/ (including the fetched vendor tree)
#
# Vendor sources (GPL-2.0, compiled from where they are, never copied here):
#   default   the public repo VENDOR_REPO at VENDOR_COMMIT, fetched into
#             build/vendor-src (needs git and network once)
#   override  make VENDOR_DIR=<path to a sunxi-nand-v12 tree>
# Either way the files used must match vendor.sha256 (VENDOR_SHA_CHECK=0 to
# skip, e.g. to try another vendor version).

VENDOR_REPO	?= https://github.com/Vicy-DE/sunxi-nand-bsp-port
VENDOR_COMMIT	?= 3d1606772adab6cfde3b5c74b97e57d87b580a7b
VENDOR_SUBDIR	?= drivers/sunxi-nand-v12
VENDOR_DIR	?=
VENDOR_SHA_CHECK ?= 1
STRICT		?= 1

CC		?= gcc
PYTHON		?= python3
BUILD		:= $(CURDIR)/build
RR		:= $(abspath $(CURDIR)/../..)

ifeq ($(strip $(VENDOR_DIR)),)
VSRC		:= $(BUILD)/vendor-src/$(VENDOR_SUBDIR)
VFETCH		:= $(BUILD)/vendor-src/.fetched-$(VENDOR_COMMIT)
else
VSRC		:= $(abspath $(VENDOR_DIR))
VFETCH		:=
endif
VSTAMP		:= $(BUILD)/.vendor-ok-$(shell printf %s '$(VSRC)' | sha1sum | cut -c1-12)

# own code: as strict as the rest of the repository
OWN_CFLAGS	:= -std=gnu11 -O2 -Wall -Wextra -Werror
NEW_INC		:= -I$(RR) -I$(RR)/test -I$(CURDIR)
# files that include the vendor headers: those are seen as system headers
VEND_INC	:= -isystem $(VSRC)/lib/src/include -include $(CURDIR)/vendor_shim.h
# the vendor code as it is: 2013 C, 32-bit casts on paths not executed here
VENDOR_CFLAGS	:= -std=gnu89 -O2 -w

CORE_SRC	:= $(RR)/hynix_rr.c $(RR)/test/hynix_model.c
UBOOT_SRC	:= $(RR)/uboot/nand_hynix_rr.c $(RR)/test/uboot_env.c \
		   $(RR)/test/sunxi_nfc_model.c
NEW_HDRS	:= $(RR)/hynix_rr.h $(RR)/test/hynix_model.h eq_common.h

PROGS		:= $(BUILD)/vendor_trace $(BUILD)/new_trace_core $(BUILD)/new_trace_uboot
TRACES		:= $(BUILD)/vendor.trace $(BUILD)/new-core.trace $(BUILD)/new-uboot.trace

.PHONY: all check compare report selftest traces clean vendor-src
.DELETE_ON_ERROR:

all: check

# --- vendor tree ----------------------------------------------------------

$(BUILD)/vendor-src/.fetched-%:
	rm -rf $(BUILD)/vendor-src
	mkdir -p $(BUILD)/vendor-src
	git -C $(BUILD)/vendor-src init -q
	git -C $(BUILD)/vendor-src fetch -q --depth 1 $(VENDOR_REPO) $*
	git -C $(BUILD)/vendor-src -c advice.detachedHead=false checkout -q FETCH_HEAD
	touch $@

$(VSTAMP): vendor.sha256 $(VFETCH) | $(BUILD)
ifeq ($(VENDOR_SHA_CHECK),1)
	cd $(VSRC) && sha256sum --quiet -c $(CURDIR)/vendor.sha256
endif
	@echo "vendor sources: $(VSRC)" > $@

vendor-src: $(VSTAMP)

$(BUILD):
	mkdir -p $@

# --- objects --------------------------------------------------------------

# NFC_Read (the controller driver's DMA/ECC page read) is renamed away; the
# harness provides the page read (vendor_env.c)
$(BUILD)/nfc_for_boot0.o: $(VSTAMP) vendor_shim.h
	$(CC) $(VENDOR_CFLAGS) $(VEND_INC) -DNFC_Read=vendor_NFC_Read_replaced \
		-c $(VSRC)/lib/src/boot0/nfc_for_boot0.c -o $@

$(BUILD)/nand_simple_for_boot0.o: $(VSTAMP) vendor_shim.h
	$(CC) $(VENDOR_CFLAGS) $(VEND_INC) \
		-c $(VSRC)/lib/src/boot0/nand_simple_for_boot0.c -o $@

$(BUILD)/vendor_env.o: vendor_env.c $(VSTAMP) vendor_shim.h $(NEW_HDRS)
	$(CC) $(OWN_CFLAGS) $(VEND_INC) $(NEW_INC) -c $< -o $@

$(BUILD)/vendor_trace.o: vendor_trace.c $(VSTAMP) vendor_shim.h $(NEW_HDRS)
	$(CC) $(OWN_CFLAGS) $(VEND_INC) $(NEW_INC) -c $< -o $@

$(BUILD)/eq_common.o: eq_common.c $(NEW_HDRS) | $(BUILD)
	$(CC) $(OWN_CFLAGS) $(NEW_INC) -c $< -o $@

# --- programs -------------------------------------------------------------

# hynix_model.c (the chip) needs hynix_rr.c only for the register list
# hynix_rr_reg_addr[]; no hynix_rr_* function is called by vendor_trace
$(BUILD)/vendor_trace: $(BUILD)/vendor_trace.o $(BUILD)/vendor_env.o \
		$(BUILD)/nfc_for_boot0.o $(BUILD)/nand_simple_for_boot0.o \
		$(BUILD)/eq_common.o $(CORE_SRC) $(NEW_HDRS)
	$(CC) $(OWN_CFLAGS) $(NEW_INC) $(filter %.o,$^) $(CORE_SRC) -o $@

$(BUILD)/new_trace_core: new_trace.c $(BUILD)/eq_common.o $(CORE_SRC) $(NEW_HDRS)
	$(CC) $(OWN_CFLAGS) $(NEW_INC) $< $(BUILD)/eq_common.o $(CORE_SRC) -o $@

$(BUILD)/new_trace_uboot: new_trace.c $(BUILD)/eq_common.o $(CORE_SRC) $(UBOOT_SRC) $(NEW_HDRS)
	$(CC) $(OWN_CFLAGS) $(NEW_INC) -I$(RR)/test/uboot_shim -DVARIANT_UBOOT \
		$< $(BUILD)/eq_common.o $(CORE_SRC) $(UBOOT_SRC) \
		-Wl,--wrap=hm_cycle -o $@

# --- run ------------------------------------------------------------------

traces: $(PROGS)
	$(BUILD)/vendor_trace > $(BUILD)/vendor.trace
	$(BUILD)/new_trace_core > $(BUILD)/new-core.trace
	$(BUILD)/new_trace_uboot > $(BUILD)/new-uboot.trace

check: compare selftest

compare: traces
	$(PYTHON) -I compare.py --strict=$(STRICT) \
		--vendor $(BUILD)/vendor.trace \
		--new core=$(BUILD)/new-core.trace \
		--new uboot=$(BUILD)/new-uboot.trace \
		--report $(BUILD)/report.txt

report: check
	cp $(BUILD)/report.txt report.txt

selftest: traces
	$(PYTHON) -I compare.py --selftest \
		--vendor $(BUILD)/vendor.trace \
		--new core=$(BUILD)/new-core.trace \
		--new uboot=$(BUILD)/new-uboot.trace

clean:
	rm -rf $(BUILD)
