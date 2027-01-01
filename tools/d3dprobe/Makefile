# Self-contained standalone Makefile for Glass7 Windows 7 SP1 x64 Direct3D / Aero Probe (G7D3D.EXE).
# Callable directly via: make -C tools/d3dprobe [all|clean]
# Zero UCRT/CRT dependency; static links strictly against Windows 7 inbox libraries.

ifeq ($(origin CC),default)
CC := x86_64-w64-mingw32-gcc
endif
WINDRES ?= x86_64-w64-mingw32-windres

OUT ?= ../../build/x64/G7D3D.EXE

RES_OBJ := $(OUT:.EXE=_res.o)
ifeq ($(RES_OBJ),$(OUT))
RES_OBJ := $(OUT).res.o
endif

CFLAGS := -std=c99 -Os -Wall -Wextra -Werror -Wpedantic -Wshadow \
          -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
          -fno-tree-loop-distribute-patterns \
          -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN \
          -I.

LDFLAGS := -nostdlib -s \
           -Wl,--entry,entry \
           -Wl,--subsystem,console:6.0 \
           -Wl,--major-os-version,6,--minor-os-version,0 \
           -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
           -Wl,--no-insert-timestamp \
           -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section

LIBS := -lkernel32 -luser32 -lgdi32 -ladvapi32

.PHONY: all clean

all: $(OUT)

$(RES_OBJ): g7d3d.rc g7d3d.manifest Makefile
	mkdir -p "$(dir $(OUT))"
	$(WINDRES) --input-format=rc --output-format=coff -F pe-x86-64 g7d3d.rc -o "$@.tmp"
	mv -f "$@.tmp" "$@"

$(OUT): g7d3d.c g7d3d_abi.h $(RES_OBJ) Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7d3d.c $(RES_OBJ) -o "$@.tmp" $(LDFLAGS) $(LIBS)
	mv -f "$@.tmp" "$@"

# Remove only d3dprobe-owned build outputs; never clobber peer Glass7 binaries.
clean:
	rm -f "$(OUT)" "$(OUT).tmp" "$(RES_OBJ)" "$(RES_OBJ).tmp"
