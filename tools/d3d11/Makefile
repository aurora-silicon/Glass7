# Self-contained Windows 7+ Direct3D 11 E2E Probe Makefile (G7D11.EXE).
# Callable via: make -C tools/d3d11 [all|x64|x86|shaders|verify|clean]

CC64     ?= x86_64-w64-mingw32-gcc
CC32     ?= i686-w64-mingw32-gcc
OBJDUMP64 ?= x86_64-w64-mingw32-objdump
OBJDUMP32 ?= i686-w64-mingw32-objdump
PYTHON   ?= python3

OUT_X64 ?= ../../build/x64/G7D11.EXE
OUT_X86 ?= ../../build/x86/G7D11.EXE

CFLAGS_COMMON := -std=c99 -Os -Wall -Wextra -Werror -Wshadow \
                 -ffreestanding -fno-builtin -fno-stack-protector -fno-ident \
                 -fno-tree-loop-distribute-patterns \
                 -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN \
                 -I.

LDFLAGS_COMMON := -nostdlib -s \
                  -Wl,--subsystem,console:6.0 \
                  -Wl,--major-os-version,6,--minor-os-version,0 \
                  -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
                  -Wl,--no-insert-timestamp \
                  -Wl,--dynamicbase,--nxcompat,--enable-reloc-section

LDFLAGS_X64 := $(LDFLAGS_COMMON) -Wl,--entry,entry,--disable-high-entropy-va
LDFLAGS_X86 := $(LDFLAGS_COMMON) -Wl,--entry,_entry

LIBS := -lkernel32 -luser32 -lgdi32

.PHONY: all x64 x86 both shaders verify clean

all: x64

x64: $(OUT_X64)

x86: $(OUT_X86)

both: x64 x86

shaders: g7d11_shaders.h

g7d11_shaders.h: gen_shaders.py
	$(PYTHON) -B gen_shaders.py --out "$@.tmp"
	mv -f "$@.tmp" "$@"

$(OUT_X64): g7d11.c g7d11_shaders.h Makefile
	mkdir -p "$(dir $(OUT_X64))"
	$(CC64) $(CFLAGS_COMMON) g7d11.c -o "$@.tmp" $(LDFLAGS_X64) $(LIBS)
	mv -f "$@.tmp" "$@"

$(OUT_X86): g7d11.c g7d11_shaders.h Makefile
	mkdir -p "$(dir $(OUT_X86))"
	$(CC32) $(CFLAGS_COMMON) g7d11.c -o "$@.tmp" $(LDFLAGS_X86) $(LIBS)
	mv -f "$@.tmp" "$@"

verify: $(OUT_X64)
	$(PYTHON) -B gen_shaders.py --check g7d11_shaders.h
	$(OBJDUMP64) -p "$(OUT_X64)" | grep -E 'DLL Name:|vma:|Subsystem|MajorOperatingSystemVersion|MinorOperatingSystemVersion'

clean:
	rm -f "$(OUT_X64)" "$(OUT_X64).tmp" "$(OUT_X86)" "$(OUT_X86).tmp"
