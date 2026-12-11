# Backstop build.
#
#   make            host build: core library, simulator, unit tests
#   make test       run unit tests on the host
#   make sim        run the demo scenario on the host
#   make qnx        cross-compile the QNX services (needs QNX SDP 8.0 env:
#                   source ~/qnxsdp/qnxsdp-env.sh)
#   make models     retrain demo models (python3 + numpy)
#   make replay     dashboard replaying a run recorded on QNX (python3 only)
#   make compare    fault campaign: no guard vs. watchdog vs. Backstop
#   make guard      the guard itself dies: with and without the driver fallback
#
# SPDX-License-Identifier: Apache-2.0

CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wshadow -Wno-unused-parameter -Iinclude
LDLIBS  += -lm

BUILD   := build/host
CORE    := plant_model safe_ctl guard_core stats mlp report sim ed25519 signing adversary
CORE_O  := $(addprefix $(BUILD)/,$(addsuffix .o,$(CORE)))

.PHONY: all test sim web campaign compare guard verify replay qnx models policy clean

all: $(BUILD)/bs_sim $(BUILD)/test_core $(BUILD)/bs_web $(BUILD)/bs_campaign $(BUILD)/bs_sign $(BUILD)/bs_verify

$(BUILD)/bs_web: src/web/bs_web.c $(BUILD)/libbackstop.a
	$(CC) $(CFLAGS) $< $(BUILD)/libbackstop.a $(LDLIBS) -lpthread -o $@

# dashboard against the in-process simulator: http://localhost:8080/
web: $(BUILD)/bs_web
	./$(BUILD)/bs_web --sim

$(BUILD)/%.o: src/core/%.c $(wildcard include/backstop/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/libbackstop.a: $(CORE_O)
	$(AR) rcs $@ $^

$(BUILD)/bs_sim: tools/bs_sim.c $(BUILD)/libbackstop.a
	$(CC) $(CFLAGS) $< $(BUILD)/libbackstop.a $(LDLIBS) -o $@

$(BUILD)/bs_verify: tools/bs_verify.c $(BUILD)/libbackstop.a
	$(CC) $(CFLAGS) $< $(BUILD)/libbackstop.a $(LDLIBS) -o $@

# exhaustive check of the guard decision logic (all reachable states)
verify: $(BUILD)/bs_verify
	./$(BUILD)/bs_verify
	./$(BUILD)/bs_verify -R 5 -P 6 -H 6 -L 3 -B 4

$(BUILD)/bs_sign: tools/bs_sign.c $(BUILD)/libbackstop.a
	$(CC) $(CFLAGS) $< $(BUILD)/libbackstop.a $(LDLIBS) -o $@

$(BUILD)/bs_campaign: tools/bs_campaign.c $(BUILD)/libbackstop.a
	$(CC) $(CFLAGS) $< $(BUILD)/libbackstop.a $(LDLIBS) -o $@

# measured fault campaign (markdown table)
campaign: $(BUILD)/bs_campaign
	./$(BUILD)/bs_campaign -n 100 --md

# same trials with no guard, with a 100 ms watchdog, and with Backstop
compare: $(BUILD)/bs_campaign
	./$(BUILD)/bs_campaign -n 100 --compare --md

# the guard process itself dies at a random moment
guard: $(BUILD)/bs_campaign
	./$(BUILD)/bs_campaign -n 100 --guard --md

# no build, no QNX: the dashboard replays www/recordings/demo.json
replay:
	@echo "open http://localhost:8000/"
	python3 -m http.server -d www 8000

$(BUILD)/test_core: tests/test_core.c $(BUILD)/libbackstop.a
	$(CC) $(CFLAGS) $< $(BUILD)/libbackstop.a $(LDLIBS) -o $@

$(BUILD):
	mkdir -p $@

test: $(BUILD)/test_core
	./$(BUILD)/test_core

sim: $(BUILD)/bs_sim
	./$(BUILD)/bs_sim --csv $(BUILD)/trace.csv

models:
	python3 tools/train.py

qnx:
	$(MAKE) -f qnx.mk

# Security policy for the QNX image: all type declarations first (the two
# files reference each other's types), then the rules. Needs the QNX SDP env.
policy: build/policy/full.bin
build/policy/full.secpol: policy/system.secpol policy/backstop.secpol
	mkdir -p $(@D)
	grep -h '^type ' $^ > $@
	grep -h -v '^type ' $^ >> $@
build/policy/full.bin: build/policy/full.secpol
	secpolcompile -o $@ $<

clean:
	rm -rf build
