# Standalone build & verification for Glass7 NT 6.0-6.3 x64 NDIS 6.0 network driver
# Invocation from repo root: make -C drivers/network [all|verify|e2e|clean]

CC64      ?= x86_64-w64-mingw32-gcc
OBJDUMP64 ?= x86_64-w64-mingw32-objdump
HOST_CC   ?= cc
PYTHON    ?= python3
OUT_DIR   ?= ../../build/x64
REPORT    ?=

DDK64     := $(abspath $(dir $(shell $(CC64) -print-file-name=libntoskrnl.a))/../include/ddk)

SYS_OUT   := $(OUT_DIR)/g7net.sys
INF_OUT   := $(OUT_DIR)/g7net.inf
BIND_OUT  := $(OUT_DIR)/g7netbind.exe
OBJ_OUT   := $(OUT_DIR)/g7net.o

# Freestanding AMD64 Ring-0 flags:
# - _AMD64_=1, _WIN32_WINNT=0x0600, NTDDI_VERSION=0x06000000 (Windows Vista RTM baseline)
# - -mno-red-zone -mgeneral-regs-only: zero red zone, zero FPU/MMX/SSE in Ring 0
# - Default -fasynchronous-unwind-tables emits valid AMD64 .pdata / UNWIND_INFO v1
KFLAGS := -isystem "$(DDK64)" -std=gnu11 -Os -Wall -Wextra -Werror -Wno-unused-parameter \
          -ffreestanding -fno-stack-protector -mno-red-zone -mgeneral-regs-only \
          -fno-builtin -fno-ident -fno-tree-loop-distribute-patterns \
          -D_AMD64_=1 -D__INTRINSIC_DEFINED___faststorefence=1 \
          -D_WIN32_WINNT=0x0600 -DWINVER=0x0600 -DNTDDI_VERSION=0x06000000 \
          -DNDIS_SUPPORT_NDIS6=1

SYS_LDFLAGS := -nostdlib -s \
               -Wl,--subsystem,native:6.0,--entry,DriverEntry \
               -Wl,--image-base,0x140000000,--file-alignment,0x200,--section-alignment,0x1000 \
               -Wl,--major-os-version,6,--minor-os-version,0 \
               -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
               -Wl,--enable-reloc-section,--no-insert-timestamp \
               -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--disable-tsaware

BIND_CFLAGS := -std=gnu11 -Os -Wall -Wextra -Werror \
               -ffreestanding -fno-stack-protector -mno-red-zone -mgeneral-regs-only \
               -fno-builtin -fno-ident -fno-tree-loop-distribute-patterns \
               -D__INTRINSIC_DEFINED___faststorefence=1 \
               -D_WIN32_WINNT=0x0600 -DWINVER=0x0600

BIND_LDFLAGS := -nostdlib -s \
                -Wl,--subsystem,console:6.0,--entry,entry \
                -Wl,--major-os-version,6,--minor-os-version,0 \
                -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
                -Wl,--no-insert-timestamp,--dynamicbase,--nxcompat,--disable-high-entropy-va

.PHONY: all verify e2e clean

all: $(SYS_OUT) $(INF_OUT) $(BIND_OUT)

$(OUT_DIR):
	mkdir -p "$(OUT_DIR)"

$(OBJ_OUT): g7net.c ndis6_abi.h Makefile | $(OUT_DIR)
	$(CC64) $(KFLAGS) -c $< -o $@

$(SYS_OUT): $(OBJ_OUT) Makefile | $(OUT_DIR)
	$(CC64) $(SYS_LDFLAGS) -o $@ $< -lndis -lhal

$(INF_OUT): g7net.inf | $(OUT_DIR)
	cp $< $@

$(BIND_OUT): g7netbind.c Makefile | $(OUT_DIR)
	$(CC64) $(BIND_CFLAGS) $< -o $@ $(BIND_LDFLAGS) -lsetupapi -lcfgmgr32 -ladvapi32 -lkernel32

verify: all
	$(PYTHON) -B verify_network.py \
	  --out-dir "$(OUT_DIR)" \
	  --cc64 "$(CC64)" \
	  --objdump64 "$(OBJDUMP64)" \
	  --host-cc "$(HOST_CC)" \
	  --audit-only \
	  $(if $(REPORT),--report "$(REPORT)",)

e2e: all
	$(PYTHON) -B verify_network.py \
	  --out-dir "$(OUT_DIR)" \
	  --cc64 "$(CC64)" \
	  --objdump64 "$(OBJDUMP64)" \
	  --host-cc "$(HOST_CC)" \
	  $(if $(REPORT),--report "$(REPORT)",)

clean:
	rm -f "$(SYS_OUT)" "$(INF_OUT)" "$(BIND_OUT)" "$(OBJ_OUT)"
