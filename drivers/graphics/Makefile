# Self-contained NT 6.0-6.3 AMD64 Makefile for Glass7 Guest Graphics (G7GFX.EXE).
# Callable directly via: make -C drivers/graphics [all|clean]
# Zero dependency on GlassXP or Glass9x.

ifeq ($(origin CC),default)
CC := x86_64-w64-mingw32-gcc
endif
WINDRES ?= x86_64-w64-mingw32-windres

OUT           ?= ../../build/x64/G7GFX.EXE
GXP_INCDIR    ?= ../../include
BRIDGE_INCDIR ?= ../bridge

RES_OBJ := $(OUT:.EXE=_res.o)
ifeq ($(RES_OBJ),$(OUT))
RES_OBJ := $(OUT).res.o
endif

CFLAGS := -std=c99 -Os -Wall -Wextra -Werror -Wpedantic -Wconversion -Wshadow \
          -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
          -fno-tree-loop-distribute-patterns \
          -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN \
          -I"$(GXP_INCDIR)" -I"$(BRIDGE_INCDIR)" -I.

LDFLAGS := -nostdlib -s \
           -Wl,--entry,entry \
           -Wl,--subsystem,console:6.0 \
           -Wl,--major-os-version,6,--minor-os-version,0 \
           -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
           -Wl,--no-insert-timestamp \
           -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section

LIBS := -lkernel32 -luser32 -lgdi32 -ladvapi32

HEADERS := g7gfx_abi.h $(GXP_INCDIR)/gxp.h $(GXP_INCDIR)/gxp_boards.h \
           $(GXP_INCDIR)/gxp_os.h $(BRIDGE_INCDIR)/panel_abi.h

.PHONY: all clean

all: $(OUT)

$(RES_OBJ): g7gfx.rc g7gfx.manifest Makefile
	mkdir -p "$(dir $(OUT))"
	$(WINDRES) --input-format=rc --output-format=coff -F pe-x86-64 g7gfx.rc -o "$@.tmp"
	mv -f "$@.tmp" "$@"

$(OUT): g7gfx.c $(RES_OBJ) $(HEADERS) Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7gfx.c $(RES_OBJ) -o "$@.tmp" $(LDFLAGS) $(LIBS)
	mv -f "$@.tmp" "$@"

# Remove only graphics-owned build outputs; never clobber peer binaries.
clean:
	rm -f "$(OUT)" "$(OUT).tmp" "$(RES_OBJ)" "$(RES_OBJ).tmp"
