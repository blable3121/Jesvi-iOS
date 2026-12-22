# mali-metal/tables: Metal -> Mali-G72 (Bifrost v6) translation tables and host tests.
#
#   make test    build libmmt.a and the host test suite against the PanVK pin's Mesa
#                (default MESA_OUT=../out/mesa from ../tools/mesa-host.sh) and run it
#   make clean   remove out/host (the Mesa build under MESA_OUT stays)
CC        ?= cc
AR        ?= ar
MESA_OUT  ?= ../out/mesa
OUT        = out/host
CFLAGS_F   = $(firstword $(wildcard $(MESA_OUT)/mali-metal.cflags $(MESA_OUT)/mmt.cflags))
LIBS_F     = $(firstword $(wildcard $(MESA_OUT)/mali-metal.libs $(MESA_OUT)/mmt.libs))
MESA_CFLAGS = $(shell cat $(CFLAGS_F) 2>/dev/null)
MESA_LIBS   = $(shell cat $(LIBS_F) 2>/dev/null)

CFLAGS    ?= -O1 -g
override CFLAGS += -std=c11 -Wall -Werror -Wno-unused-function -DPAN_ARCH=6 -Iinclude -Isrc
SAN       ?= address,undefined
ifneq ($(SAN),)
override CFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer -fno-sanitize-recover=all
override LDFLAGS += -fsanitize=$(SAN)
endif

SRC   = src/mmt_format.c src/mmt_blend.c src/mmt_depth.c src/mmt_sampler.c \
        src/mmt_raster.c src/mmt_pass.c
TESTS = tests/test_main.c tests/test_format.c tests/test_blend.c tests/test_depth.c \
        tests/test_sampler.c tests/test_raster.c tests/test_pass.c tests/mesa_cross.c
LIB_OBJS  = $(patsubst %.c,$(OUT)/%.o,$(SRC))
TEST_OBJS = $(patsubst %.c,$(OUT)/%.o,$(TESTS))

.PHONY: test lib clean
.DELETE_ON_ERROR:
.DEFAULT_GOAL := test

$(MESA_OUT)/.stamp-check:
	@if [ -z "$(CFLAGS_F)" ] || [ -z "$(LIBS_F)" ]; then \
		echo "mmt: no Mesa host build at $(MESA_OUT): run ../tools/mesa-host.sh first"; \
		exit 1; \
	fi

$(OUT)/%.o: %.c include/mmt_tables.h include/mmt_metal.h src/mmt_internal.h
	@if [ -z "$(CFLAGS_F)" ]; then echo "mmt: no Mesa host build at $(MESA_OUT)"; exit 1; fi
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(MESA_CFLAGS) -c $< -o $@

$(OUT)/libmmt.a: $(LIB_OBJS)
	@mkdir -p $(dir $@)
	$(AR) rcs $@ $^

lib: $(OUT)/libmmt.a

$(OUT)/mmt_test: $(OUT)/libmmt.a $(TEST_OBJS)
	$(CC) $(LDFLAGS) $(TEST_OBJS) $(OUT)/libmmt.a $(MESA_LIBS) -o $@

test: $(OUT)/mmt_test
	$(OUT)/mmt_test

clean:
	rm -rf $(OUT)
