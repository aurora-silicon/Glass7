ifeq ($(origin CC),default)
CC      := x86_64-w64-mingw32-gcc
endif
WINDRES ?= x86_64-w64-mingw32-windres
OUT     ?= ../../build/x64/G7SMC.EXE
OUT_WMI ?= ../../build/x64/G7POWER_WMI.EXE
GXP_INC ?= ../../include

GXP_HDRS := $(GXP_INC)/gxp.h $(GXP_INC)/gxp_boards.h $(GXP_INC)/gxp_boards_gen.inc
RES_OBJ  := $(OUT:.EXE=_res.o)
ifeq ($(RES_OBJ),$(OUT))
RES_OBJ  := $(OUT).res.o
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

WMI_CFLAGS := -std=c99 -Os -Wall -Wextra -Werror \
              -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
              -fno-tree-loop-distribute-patterns \
              -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DG7POWER_FREESTANDING=1

LDFLAGS := -nostdlib -s \
           -Wl,--entry,entry \
           -Wl,--subsystem,console:6.0 \
           -Wl,--major-os-version,6,--minor-os-version,0 \
           -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
           -Wl,--no-insert-timestamp \
           -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section

LIBS     := -lkernel32 -luser32 -lgdi32 -lshell32
WMI_LIBS := -lkernel32 -lole32 -loleaut32 -lwbemuuid

.PHONY: all clean

all: $(OUT) $(OUT_WMI)

$(RES_OBJ): g7smc.rc g7smc.manifest Makefile
	mkdir -p "$(dir $(OUT))"
	$(WINDRES) --input-format=rc --output-format=coff -F pe-x86-64 g7smc.rc -o $@

$(OUT): g7smc.c $(RES_OBJ) $(GXP_HDRS) Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7smc.c $(RES_OBJ) -o $@ $(LDFLAGS) $(LIBS)

$(OUT_WMI): g7power_wmi.c $(GXP_HDRS) $(GXP_INC)/gxp_os.h ../bridge/panel_abi.h Makefile
	mkdir -p "$(dir $(OUT_WMI))"
	$(CC) $(WMI_CFLAGS) g7power_wmi.c -o "$@.tmp" $(LDFLAGS) $(WMI_LIBS)
	mv -f "$@.tmp" "$@"

clean:
	rm -f "$(OUT)" "$(RES_OBJ)" "$(OUT_WMI)" "$(OUT_WMI).tmp"
