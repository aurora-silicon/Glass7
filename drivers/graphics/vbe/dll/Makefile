# Self-contained NT 6.0/6.1 AMD64 Makefile for Glass7 XDDM Display DLL (G7DISP.DLL).
# Callable directly via: make -C drivers/graphics/vbe/dll [all|verify|test|e2e|clean]
# Zero dependency on GlassXP, Glass9x, or external DDK trees.

CC64      ?= x86_64-w64-mingw32-gcc
DLLTOOL64 ?= x86_64-w64-mingw32-dlltool
OBJDUMP64 ?= x86_64-w64-mingw32-objdump
HOST_CC   ?= cc
PYTHON    ?= python3

OUT_DIR   ?= ../../../../build/x64
OUT       ?= $(OUT_DIR)/G7DISP.DLL
OBJ_DIR   ?= $(OUT_DIR)/g7disp-obj
TEST_DIR  ?= $(abspath ../../../../build/test/g7disp)

WIN32K_LIB := $(OBJ_DIR)/libwin32k.a
G7DISP_OBJ := $(OBJ_DIR)/g7disp.o
HOST_TEST  := $(TEST_DIR)/e2e_host_test

# Freestanding AMD64 Ring-0 session DLL flags:
# - Zero red-zone, zero FPU/MMX/SSE/AVX, zero CRT, zero stack protector.
# - Default -fasynchronous-unwind-tables emits valid AMD64 .pdata / UNWIND_INFO v1.
KFLAGS := -std=gnu11 -Os -Wall -Wextra -Werror -Wshadow \
          -ffreestanding -fno-stack-protector -mno-red-zone -mgeneral-regs-only \
          -fno-builtin -fno-ident -fno-tree-loop-distribute-patterns \
          -D_AMD64_=1 -I.

# Native NT 6.0 kernel-mode GDI display driver DLL flags:
# - PE32+ DLL (IMAGE_FILE_DLL) with SUBSYSTEM_NATIVE 6.0 (Vista SP2 & Win7 SP1)
# - Entry point AND export both point to DrvEnableDriver (standard GDI_DRIVER ABI)
# - Exact CheckSum computed by GNU ld for native subsystem
# - Non-empty DIR64 .reloc, deterministic zero timestamp, DYNAMIC_BASE | NX_COMPAT
DLLLDFLAGS := -shared -nostdlib -s \
              -Wl,--subsystem,native:6.0,--entry,DrvEnableDriver \
              -Wl,--image-base,0x180000000,--file-alignment,0x200,--section-alignment,0x1000 \
              -Wl,--major-os-version,6,--minor-os-version,0 \
              -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
              -Wl,--enable-reloc-section,--no-insert-timestamp \
              -Wl,--nxcompat,--dynamicbase,--disable-high-entropy-va,--disable-tsaware

HOST_SAN ?= -fsanitize=address,undefined

.PHONY: all verify test e2e clean

all: $(OUT)

$(OBJ_DIR) $(TEST_DIR):
	mkdir -p "$@"

$(WIN32K_LIB): win32k.def Makefile | $(OBJ_DIR)
	$(DLLTOOL64) -m i386:x86-64 -d win32k.def -l "$@.tmp"
	mv -f "$@.tmp" "$@"

$(G7DISP_OBJ): g7disp.c xddm_abi.h Makefile | $(OBJ_DIR)
	$(CC64) $(KFLAGS) -c g7disp.c -o "$@.tmp"
	mv -f "$@.tmp" "$@"

$(OUT): $(G7DISP_OBJ) $(WIN32K_LIB) g7disp.def Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC64) $(DLLLDFLAGS) -o "$@.tmp" $(G7DISP_OBJ) g7disp.def $(WIN32K_LIB)
	mv -f "$@.tmp" "$@"

verify: $(OUT) verify_g7disp.py xddm_abi.h
	mkdir -p "$(TEST_DIR)"
	$(PYTHON) -B verify_g7disp.py \
		--dll "$(OUT)" \
		--cc64 "$(CC64)" \
		--dlltool64 "$(DLLTOOL64)" \
		--objdump64 "$(OBJDUMP64)" \
		--report "$(TEST_DIR)/pe-verify-report.json"

$(HOST_TEST): e2e_host_test.c g7disp.c xddm_abi.h Makefile | $(TEST_DIR)
	$(HOST_CC) -std=gnu11 -O2 -Wall -Wextra -Werror -Wshadow $(HOST_SAN) \
		-DG7DISP_HOST_TEST -I. \
		e2e_host_test.c g7disp.c -o "$@.tmp"
	mv -f "$@.tmp" "$@"

test: $(HOST_TEST)
	"$(HOST_TEST)" --report "$(TEST_DIR)/e2e-host-report.json"

e2e: verify test

# Remove only G7DISP-owned outputs; never clobber peer binaries in $(OUT_DIR).
clean:
	rm -f "$(OUT)" "$(OUT).tmp"
	rm -rf "$(OBJ_DIR)" "$(TEST_DIR)"
