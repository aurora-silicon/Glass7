ifeq ($(origin CC),default)
CC      := x86_64-w64-mingw32-gcc
endif
WINDRES ?= x86_64-w64-mingw32-windres
OBJDUMP ?= x86_64-w64-mingw32-objdump
PYTHON  ?= python3
HOST_CC ?= cc
OUT     ?= ../../build/x64/G7SMC.EXE
GXP_INC ?= ../../include

GXP_H   := $(GXP_INC)/gxp.h
RES_OBJ := $(OUT:.EXE=_res.o)
ifeq ($(RES_OBJ),$(OUT))
RES_OBJ := $(OUT).res.o
endif

ifneq ($(GXP_INC),../../include)
GXP_INC_FLAGS := -I$(GXP_INC) -DG7SMC_CUSTOM_GXP_INC=1
else
GXP_INC_FLAGS :=
endif

CFLAGS  := -std=c99 -Os -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow \
           -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
           -fno-tree-loop-distribute-patterns \
           -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN \
           $(GXP_INC_FLAGS)

LDFLAGS := -nostdlib -s \
           -Wl,--entry,entry \
           -Wl,--subsystem,console:6.0 \
           -Wl,--major-os-version,6,--minor-os-version,0 \
           -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
           -Wl,--no-insert-timestamp \
           -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section

LIBS    := -lkernel32 -luser32 -lgdi32 -lshell32

.PHONY: all verify e2e clean

all: $(OUT)

$(RES_OBJ): g7smc.rc g7smc.manifest Makefile
	mkdir -p "$(dir $(OUT))"
	$(WINDRES) --input-format=rc --output-format=coff -F pe-x86-64 g7smc.rc -o $@

$(OUT): g7smc.c $(RES_OBJ) $(GXP_H) Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7smc.c $(RES_OBJ) -o $@ $(LDFLAGS) $(LIBS)

verify: $(OUT)
	$(PYTHON) -B verify_smc.py --audit-only --binary "$(OUT)" --objdump "$(OBJDUMP)" --gxp-inc "$(GXP_INC)"

e2e: $(OUT)
	$(PYTHON) -B verify_smc.py --binary "$(OUT)" --objdump "$(OBJDUMP)" --host-cc "$(HOST_CC)" --gxp-inc "$(GXP_INC)" $(if $(REPORT),--report "$(REPORT)",)

clean:
	rm -f "$(OUT)" "$(RES_OBJ)"
