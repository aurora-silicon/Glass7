# Standalone Makefile for Glass7 Windows Vista/7/8.1 x64 Audio E2E Verifier (g7audio.exe).
# Callable directly via: make -C tools/audio [OUT=/path/to/g7audio.exe] [all|clean]
# Zero CRT/UCRT dependency; links strictly against Windows 7 inbox libraries.

ifeq ($(origin CC),default)
CC := x86_64-w64-mingw32-gcc
endif

OUT ?= ../../build/x64/g7audio.exe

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

LIBS := -lkernel32 -lwinmm -lsetupapi -lcfgmgr32

.PHONY: all clean

all: $(OUT)

$(OUT): g7audio.c Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(CFLAGS) g7audio.c -o "$@.tmp" $(LDFLAGS) $(LIBS)
	mv -f "$@.tmp" "$@"

clean:
	rm -f "$(OUT)" "$(OUT).tmp"
