# Self-contained NT 6.0 / 6.1 AMD64 Makefile for Glass7 Bochs VBE XPDM VideoPort Miniport (G7VBE.SYS)
# Invokable directly via: make -C drivers/graphics/vbe [all|verify|clean]
# Zero dependency on GlassXP, Glass9x, or proprietary WDK files.

CC64      ?= x86_64-w64-mingw32-gcc
DLLTOOL64 ?= x86_64-w64-mingw32-dlltool
OBJDUMP64 ?= x86_64-w64-mingw32-objdump
NM64      ?= x86_64-w64-mingw32-nm
PYTHON    ?= python3

OUT       ?= ../../../build/x64
OBJ_DIR   ?= $(OUT)/vbe-obj
SYS_OUT   ?= $(OUT)/G7VBE.SYS
IMP_LIB   := $(OBJ_DIR)/libvideoprt.a
MINIPORT_OBJ := $(OBJ_DIR)/miniport.o

# _AMD64_=1 selects exact AMD64 packing/pointer layout in MinGW DDK headers.
# -mno-red-zone -mgeneral-regs-only enforce zero red zone and zero FPU/MMX/SSE/AVX in Ring 0.
# Default -fasynchronous-unwind-tables emits valid AMD64 .pdata / UNWIND_INFO v1.
KFLAGS := -std=gnu11 -Os -Wall -Wextra -Werror -Wno-unused-parameter \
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

.PHONY: all verify clean

all: $(SYS_OUT)

$(OUT) $(OBJ_DIR):
	mkdir -p "$@"

$(IMP_LIB): videoport.def Makefile | $(OBJ_DIR)
	$(DLLTOOL64) -m i386:x86-64 -d videoport.def -l "$@.tmp" -D VIDEOPRT.SYS
	mv -f "$@.tmp" "$@"

$(MINIPORT_OBJ): miniport.c miniport.h Makefile | $(OBJ_DIR)
	$(CC64) $(KFLAGS) -c miniport.c -o "$@.tmp"
	mv -f "$@.tmp" "$@"

$(SYS_OUT): $(MINIPORT_OBJ) $(IMP_LIB) Makefile | $(OUT)
	$(CC64) $(SYSFLAGS) -o "$@.tmp" $(MINIPORT_OBJ) $(IMP_LIB)
	mv -f "$@.tmp" "$@"

verify: all
	$(PYTHON) -B verify_vbe.py \
		--sys "$(SYS_OUT)" \
		--obj "$(MINIPORT_OBJ)" \
		--cc64 "$(CC64)" \
		--dlltool64 "$(DLLTOOL64)" \
		--objdump64 "$(OBJDUMP64)" \
		--nm64 "$(NM64)" \
		--report "$(OBJ_DIR)/vbe-verify-report.json"

# Remove only vbe-owned targets; never clobber peer binaries in $(OUT).
clean:
	rm -f "$(SYS_OUT)" "$(SYS_OUT).tmp"
	rm -rf "$(OBJ_DIR)"
