# Cross-build for QNX SDP 8.0.
#
#   source ~/qnxsdp/qnxsdp-env.sh
#   make qnx                 # x86_64 (QEMU target)
#   make qnx ARCH=aarch64le  # Raspberry Pi 4 / ARM targets
#
# SPDX-License-Identifier: Apache-2.0

ARCH    ?= x86_64
QCC     ?= qcc
QFLAGS  := -Vgcc_nto$(ARCH) -O2 -g -std=gnu11 -Wall -Wextra \
           -Wno-unused-parameter -D_QNX_SOURCE -Iinclude
OUT     := build/qnx-$(ARCH)
CORE    := plant_model safe_ctl guard_core stats mlp report ed25519 signing adversary
CORE_O  := $(addprefix $(OUT)/,$(addsuffix .o,$(CORE)))

ifndef QNX_HOST
$(error QNX_HOST is not set: source qnxsdp-env.sh from your QNX SDP 8.0 install)
endif

.PHONY: all
all: $(OUT)/backstopd $(OUT)/doer $(OUT)/plantd $(OUT)/bs_web $(OUT)/bs_attack $(OUT)/bs_load

$(OUT)/bs_attack: tools/bs_attack.c
	$(QCC) $(QFLAGS) $^ -o $@

$(OUT)/bs_web: src/web/bs_web.c $(CORE_O) $(OUT)/sim.o
	$(QCC) $(QFLAGS) $^ -lm -lsocket -o $@

$(OUT)/%.o: src/core/%.c $(wildcard include/backstop/*.h) | $(OUT)
	$(QCC) $(QFLAGS) -c $< -o $@

$(OUT)/backstopd: src/guard/backstopd.c $(CORE_O)
	$(QCC) $(QFLAGS) $^ -lm -lsecpol -o $@

$(OUT)/doer: src/doer/doer.c $(OUT)/mlp.o $(OUT)/adversary.o $(OUT)/safe_ctl.o $(OUT)/plant_model.o
	$(QCC) $(QFLAGS) $^ -lm -o $@

$(OUT)/plantd: src/plant/plantd.c $(OUT)/plant_model.o $(OUT)/safe_ctl.o
	$(QCC) $(QFLAGS) $^ -lm -o $@

$(OUT):
	mkdir -p $@

$(OUT)/bs_load: tools/bs_load.c
	$(QCC) $(QFLAGS) $^ -o $@
