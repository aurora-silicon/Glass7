# Standalone Makefile for Glass7 Windows Vista/7/8.1 x64 OpenGL ICD E2E Probe (G7OGLCHECK.EXE).
# Callable directly via: make -C tools/opengl [OUT=/path/to/G7OGLCHECK.EXE] [all|verify|clean]
# Zero CRT/UCRT dependency; links strictly against Windows Vista+ inbox libraries.

ifeq ($(origin CC),default)
CC := x86_64-w64-mingw32-gcc
endif

OBJDUMP ?= x86_64-w64-mingw32-objdump
OUT ?= ../../build/x64/G7OGLCHECK.EXE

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

LIBS := -lkernel32 -luser32 -lgdi32

.PHONY: all verify clean

all: $(OUT)

$(OUT): g7oglcheck.c Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7oglcheck.c -o "$@.tmp" $(LDFLAGS) $(LIBS)
	mv -f "$@.tmp" "$@"

verify: $(OUT)
	$(OBJDUMP) -p "$(OUT)" | grep -E 'DLL Name:|vma:|Subsystem|MajorOperatingSystemVersion|MinorOperatingSystemVersion|MajorSubsystemVersion|MinorSubsystemVersion'

clean:
	rm -f "$(OUT)" "$(OUT).tmp"
