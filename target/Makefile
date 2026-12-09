# Lifeline target build.
#
#   make                         Linux shim build (gcc), for dev/CI/Docker demo
#   make TARGET=qnx              QNX 8.0 build with qcc, default x86_64
#   make TARGET=qnx ARCH=aarch64le   QNX 8.0 for Raspberry Pi 4 / aarch64 QEMU
#
# For QNX, source the SDP environment first:  source ~/qnx800/qnxsdp-env.sh

TARGET ?= linux
ARCH   ?= x86_64

ifeq ($(TARGET),qnx)
  CC      := qcc
  CFLAGS  += -Vgcc_nto$(ARCH) -D_QNX_SOURCE
  LDFLAGS += -Vgcc_nto$(ARCH)
  LDLIBS  += -lsocket
  IPC_SRC := common/ll_ipc_qnx.c
else
  CC      ?= gcc
  LDLIBS  += -lpthread -lrt -lm
  IPC_SRC := common/ll_ipc_linux.c
endif

CFLAGS += -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -Icommon
ifeq ($(TARGET),qnx)
  LDLIBS += -lm
endif

OUT := build/$(TARGET)-$(ARCH)
BIN := $(OUT)/bin

COMMON_SRC := common/ll_common.c common/ll_trace.c common/ll_state.c \
              common/ll_contracts.c common/ll_hb.c $(IPC_SRC)
COMMON_OBJ := $(patsubst %.c,$(OUT)/%.o,$(COMMON_SRC))

PROGS := sensor pumpdrv doser telemetry guardian agentd
TESTS := test_ipc

all: $(addprefix $(BIN)/,$(PROGS))

tests: $(addprefix $(BIN)/,$(TESTS))

$(OUT)/%.o: %.c common/*.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BIN)/%: $(OUT)/%/main.o $(COMMON_OBJ)
	@mkdir -p $(BIN)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

$(BIN)/test_ipc: $(OUT)/tests/test_ipc.o $(COMMON_OBJ)
	@mkdir -p $(BIN)
	$(CC) $(LDFLAGS) -o $@ $^ $(LDLIBS)

check: tests
	$(BIN)/test_ipc

clean:
	rm -rf build

.PHONY: all tests check clean
.SECONDARY:
