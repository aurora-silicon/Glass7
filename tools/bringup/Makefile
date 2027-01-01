# Standalone Makefile for Glass7 Unified Streaming Bring-Up Doctor (G7DIAG.EXE).
# Callable directly via: make -C tools/bringup [CC=...] [OUT=...] [all|clean]
# Freestanding zero-CRT PE32+ console:6.0 linking strictly Vista 6.0 inbox DLLs.

ifeq ($(origin CC),default)
CC := x86_64-w64-mingw32-gcc
endif

OUT     ?= ../../build/x64/G7DIAG.EXE
GXP_INC ?= ../../include

HEADERS := $(GXP_INC)/gxp.h $(GXP_INC)/gxp_boards.h $(GXP_INC)/gxp_boards_gen.inc \
           $(GXP_INC)/gxp_os.h

CFLAGS := -std=c11 -Os -Wall -Wextra -Werror -Wpedantic -Wshadow \
          -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
          -fno-tree-loop-distribute-patterns \
          -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN

LDFLAGS := -nostdlib -s \
           -Wl,--entry,entry \
           -Wl,--subsystem,console:6.0 \
           -Wl,--major-os-version,6,--minor-os-version,0 \
           -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
           -Wl,--no-insert-timestamp \
           -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section

LIBS := -lkernel32 -luser32 -lgdi32 -ladvapi32 -lsetupapi -lcfgmgr32

.PHONY: all clean

all: $(OUT)

$(OUT): g7diag.c $(HEADERS) Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7diag.c -o "$@.tmp" $(LDFLAGS) $(LIBS)
	mv -f "$@.tmp" "$@"

clean:
	rm -f "$(OUT)" "$(OUT).tmp"
