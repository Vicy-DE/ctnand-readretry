# SPDX-License-Identifier: GPL-2.0-or-later
#
# ctnand_rr: out-of-tree kernel module plus its tests.
#
#   make KDIR=<kernel build dir>   build ctnand_rr.ko (default: cross, ARCH=arm)
#   make check                     build and run every userspace test (host gcc)
#   make qemu-check                run the module in a QEMU guest (see README.md)
#   make vendor-check              compare the bus traces with Allwinner's boot0
#                                  code (test/vendor-equivalence/README.md)
#   make sequences                 print every bus cycle the code can send
#   make golden                    rewrite test/wire_trace.golden (review the diff!)
#   make clean
#
# Kbuild reads the Kbuild file in this directory, not this Makefile. DKMS
# calls Kbuild directly (see dkms.conf), natively on the target.
# tools/build-kmod.sh builds copies against the Debian 6.12 and Armbian
# 6.18 trees and checks warnings and symbol versions.

KDIR		?= /lib/modules/$(shell uname -r)/build
ARCH		?= arm
CROSS_COMPILE	?= arm-linux-gnueabihf-
HOSTCC		?= gcc
USER_CFLAGS	?= -std=gnu11 -O2 -Wall -Wextra -Werror
USER_DIR	?= $(CURDIR)/build-user

KMAKE = $(MAKE) -C $(KDIR) M=$(CURDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE)

CORE	:= hynix_rr.c
MODEL	:= test/hynix_model.c
# the emergency restore on a register model of the sunxi NFC
PIO	:= ctrr_pio.c test/nfc_emu.c test/sunxi_nfc_model.c
# the U-Boot glue of P6 on shim headers, transcribed U-Boot paths and the
# sunxi NFC model
UBOOT	:= uboot/nand_hynix_rr.c test/uboot_env.c test/sunxi_nfc_model.c
HEADERS	:= hynix_rr.h ctrr_pio.h $(wildcard test/*.h test/uboot_shim/*.h \
	   test/uboot_shim/linux/*.h test/uboot_shim/linux/mtd/*.h)

CORE_TESTS	:= test_otp_parse test_retry_model
UBOOT_TESTS	:= test_uboot_glue test_wire_trace
PIO_TESTS	:= test_emergency
# the SPL part of the U-Boot patches (P17) on the NFC and chip models
SPL_TESTS	:= test_spl_glue
TOOLS		:= print_sequences
PROGS		:= $(addprefix $(USER_DIR)/,$(CORE_TESTS) $(UBOOT_TESTS) $(PIO_TESTS) $(SPL_TESTS) $(TOOLS))

USER_CC = $(HOSTCC) $(USER_CFLAGS) -I$(CURDIR) -I$(CURDIR)/test

.PHONY: all modules clean check user qemu-check vendor-check sequences golden

all: modules

modules:
	$(KMAKE) modules

$(USER_DIR):
	mkdir -p $@

$(addprefix $(USER_DIR)/,$(CORE_TESTS)): $(USER_DIR)/%: test/%.c $(CORE) $(MODEL) $(HEADERS) | $(USER_DIR)
	$(USER_CC) $< $(CORE) $(MODEL) -o $@

$(addprefix $(USER_DIR)/,$(UBOOT_TESTS)): $(USER_DIR)/%: test/%.c $(CORE) $(MODEL) $(UBOOT) $(HEADERS) | $(USER_DIR)
	$(USER_CC) -I$(CURDIR)/test/uboot_shim $< $(CORE) $(MODEL) $(UBOOT) -o $@

$(addprefix $(USER_DIR)/,$(PIO_TESTS)): $(USER_DIR)/%: test/%.c $(CORE) $(MODEL) $(PIO) $(HEADERS) | $(USER_DIR)
	$(USER_CC) $< $(CORE) $(MODEL) $(PIO) -o $@

$(addprefix $(USER_DIR)/,$(SPL_TESTS)): $(USER_DIR)/%: test/%.c uboot/sunxi_nand_spl_hynix_rr.c $(CORE) $(MODEL) test/sunxi_nfc_model.c $(HEADERS) | $(USER_DIR)
	$(USER_CC) $< $(CORE) $(MODEL) test/sunxi_nfc_model.c -o $@

$(USER_DIR)/print_sequences: tools/print_sequences.c $(CORE) $(HEADERS) | $(USER_DIR)
	$(USER_CC) $< $(CORE) -o $@

user: $(PROGS)

# The wire trace must equal the golden file byte for byte: a command sequence
# only changes together with SPEC.md and a reviewed `make golden`.
check: user
	$(USER_DIR)/test_otp_parse
	$(USER_DIR)/test_retry_model
	$(USER_DIR)/test_uboot_glue
	$(USER_DIR)/test_emergency
	$(USER_DIR)/test_spl_glue
	$(USER_DIR)/test_wire_trace >$(USER_DIR)/wire_trace.txt
	@if cmp -s test/wire_trace.golden $(USER_DIR)/wire_trace.txt; then \
		echo "test_wire_trace: $$(grep -c '^==' test/wire_trace.golden) scenarios," \
		     "$$(grep -c '^[CAOIW]' test/wire_trace.golden) bus cycles," \
		     "identical to test/wire_trace.golden -> PASS"; \
	else \
		diff -u test/wire_trace.golden $(USER_DIR)/wire_trace.txt | head -40; \
		echo "test_wire_trace: differs from test/wire_trace.golden -> FAIL"; \
		exit 1; \
	fi
	@echo "check: all userspace tests passed"

golden: user
	$(USER_DIR)/test_wire_trace >test/wire_trace.golden

sequences: $(USER_DIR)/print_sequences
	$(USER_DIR)/print_sequences

# Needs qemu-system-arm, an ARM cross compiler and the Debian kernel files
# described in README.md ("QEMU test").
qemu-check:
	test/qemu/run-rr-test.sh

# Needs the vendor sources: fetched once from their public repository, or
# VENDOR_DIR=<sunxi-nand-v12 tree>.
vendor-check:
	$(MAKE) -C test/vendor-equivalence check

clean:
	rm -rf $(USER_DIR)
	if [ -d "$(KDIR)" ]; then $(KMAKE) clean; fi
