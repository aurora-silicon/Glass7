# Self-contained AMD64 NT 6.0-6.3 Makefile for the Glass7 kernel bridge.
# Invokable directly via `make -C drivers/bridge [all|verify|test|e2e|clean]`.
# Zero dependency on GlassXP or Glass9x.

CC64      ?= x86_64-w64-mingw32-gcc
OBJDUMP64 ?= x86_64-w64-mingw32-objdump
NM64      ?= x86_64-w64-mingw32-nm
HOST_CC   ?= cc
PYTHON    ?= python3

OUT       ?= ../../build/x64
OBJ_DIR   ?= $(OUT)/bridge-obj
DDK64     ?= $(abspath $(dir $(shell $(CC64) -print-file-name=libntoskrnl.a))/../include/ddk)

# _AMD64_=1 is mandatory so MinGW ddk/wdm.h uses 8-byte AMD64 IO_STACK_LOCATION packing.
# Keep default -fasynchronous-unwind-tables so PE32+ emits valid .pdata / UNWIND_INFO v1.
# -mno-red-zone + -mgeneral-regs-only enforce zero red-zone and zero FPU/MMX/SSE/AVX in Ring 0.
KFLAGS := -isystem "$(DDK64)" -std=gnu11 -Os -Wall -Wextra -Werror -Wno-unused-parameter \
          -ffreestanding -fno-stack-protector -mno-red-zone -mgeneral-regs-only \
          -fno-builtin -fno-ident -fno-tree-loop-distribute-patterns \
          -D_AMD64_=1 -D__INTRINSIC_DEFINED___faststorefence=1 \
          -D_WIN32_WINNT=0x0600 -DWINVER=0x0600 \
          -DNTDDI_VERSION=0x06000000 -DNTDDI_WINVISTA=0x06000000 \
          -I.

SYSFLAGS := -nostdlib -s \
            -Wl,--subsystem,native:6.0,--entry,DriverEntry \
            -Wl,--image-base,0x140000000,--file-alignment,0x200,--section-alignment,0x1000 \
            -Wl,--major-os-version,6,--minor-os-version,0 \
            -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
            -Wl,--enable-reloc-section,--no-insert-timestamp \
            -Wl,--nxcompat,--dynamicbase,--disable-high-entropy-va,--disable-tsaware

EXEFLAGS := -std=gnu11 -Os -Wall -Wextra -Werror -s -ffreestanding -nostdlib \
            -fno-builtin -fno-stack-protector -fno-ident -fno-tree-loop-distribute-patterns \
            -D_WIN32_WINNT=0x0600 -DWINVER=0x0600 \
            -Wl,--entry,entry,--subsystem,console:6.0 \
            -Wl,--major-os-version,6,--minor-os-version,0 \
            -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
            -Wl,--enable-reloc-section,--no-insert-timestamp \
            -Wl,--nxcompat,--dynamicbase,--disable-high-entropy-va

BRIDGE_OBJ := $(OBJ_DIR)/bridge.o $(OBJ_DIR)/wifi_kernel.o $(OBJ_DIR)/panel_kernel.o
HOST_TEST_BIN := $(OBJ_DIR)/bridge_e2e_host_test

.PHONY: all verify test e2e clean

all: $(OUT)/G7.SYS $(OUT)/G7CTL.EXE

$(OUT) $(OBJ_DIR):
	mkdir -p "$@"

$(OBJ_DIR)/bridge.o: bridge.c wifi_kernel.h panel_kernel.h \
                     ../../include/gxp.h ../../include/gxp_boards.h Makefile | $(OBJ_DIR)
	$(CC64) $(KFLAGS) -c $< -o $@

$(OBJ_DIR)/wifi_kernel.o: wifi_kernel.c wifi_abi.h wifi_kernel.h \
                          ../../include/gxp.h Makefile | $(OBJ_DIR)
	$(CC64) $(KFLAGS) -c $< -o $@

$(OBJ_DIR)/panel_kernel.o: panel_kernel.c panel_abi.h panel_kernel.h \
                           ../../include/gxp.h Makefile | $(OBJ_DIR)
	$(CC64) $(KFLAGS) -c $< -o $@

$(OUT)/G7.SYS: $(BRIDGE_OBJ) Makefile | $(OUT)
	$(CC64) $(SYSFLAGS) -o "$@.tmp" $(BRIDGE_OBJ) -lntoskrnl
	mv -f "$@.tmp" "$@"

$(OUT)/G7CTL.EXE: ctl.c ../../include/gxp.h ../../include/gxp_boards.h \
                  ../../include/gxp_os.h Makefile | $(OUT)
	$(CC64) $(EXEFLAGS) -o "$@.tmp" $< -ladvapi32 -lshell32 -luser32 -lkernel32
	mv -f "$@.tmp" "$@"

$(HOST_TEST_BIN): e2e_host_test.c bridge.c wifi_kernel.c panel_kernel.c ctl.c \
                  wifi_abi.h wifi_kernel.h panel_abi.h panel_kernel.h \
                  ../../include/gxp.h ../../include/gxp_boards.h ../../include/gxp_os.h \
                  test_inc/ddk/ntifs.h test_inc/ddk/ntddk.h test_inc/windows.h Makefile | $(OBJ_DIR)
	$(HOST_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-unused-parameter \
		-DG7_BRIDGE_HOST_TEST -DG7_HOST_TEST_X64 \
		-I./test_inc -I. \
		e2e_host_test.c bridge.c wifi_kernel.c panel_kernel.c ctl.c \
		-o "$@.tmp"
	mv -f "$@.tmp" "$@"

test: all $(HOST_TEST_BIN)
	"$(HOST_TEST_BIN)" \
		--sys-path "$(OUT)/G7.SYS" \
		--exe-path "$(OUT)/G7CTL.EXE" \
		--report "$(OBJ_DIR)/bridge-e2e-report.json"

verify: all
	$(PYTHON) -B verify_bridge.py \
		--out-dir "$(OUT)" \
		--obj-dir "$(OBJ_DIR)" \
		--cc64 "$(CC64)" \
		--objdump64 "$(OBJDUMP64)" \
		--nm64 "$(NM64)" \
		--report "$(OBJ_DIR)/bridge-verify-report.json"

e2e: verify test

# Only remove bridge-owned targets; never clobber peer binaries in $(OUT).
clean:
	rm -f "$(OUT)/G7.SYS" "$(OUT)/G7.SYS.tmp" "$(OUT)/G7CTL.EXE" "$(OUT)/G7CTL.EXE.tmp"
	rm -rf "$(OBJ_DIR)"
