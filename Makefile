CC32 ?= i686-w64-mingw32-gcc
CC64 ?= x86_64-w64-mingw32-gcc
FLAGS = -Os -Wall -Wextra -Werror -ffreestanding -nostdlib \
        -Wl,--subsystem,console:6.0,--no-insert-timestamp
LIBS = -lsetupapi -lcfgmgr32 -lkernel32

.PHONY: all
all: build/g7pnp-x86.exe build/g7pnp-x64.exe

build/g7pnp-x86.exe: tools/g7pnp.c
	mkdir -p build
	$(CC32) $(FLAGS) -Wl,--entry,_entry -o $@ $< $(LIBS)

build/g7pnp-x64.exe: tools/g7pnp.c
	mkdir -p build
	$(CC64) $(FLAGS) -Wl,--entry,entry -o $@ $< $(LIBS)

.PHONY: console-x64
console-x64: build/x64/G7CON.EXE

build/x64/G7CON.EXE: tools/console/g7console.c
	mkdir -p build/x64
	$(CC64) -Os -Werror -Wl,--no-insert-timestamp -fno-builtin -Wall -Wextra -nostdlib \
	    -Wl,--entry,entry -Wl,--subsystem,console -o $@ $< -lntdll -luser32 -ladvapi32 -lkernel32

.PHONY: maintenance-x64
maintenance-x64: build/x64/G7MAINT.EXE

build/x64/G7MAINT.EXE: tools/console/g7console.c tools/console/control.inc \
                        tools/console/display_update.c tools/console/display_update.h
	mkdir -p build/x64
	$(CC64) $(FLAGS) -DG7_CONTROL -fno-builtin -Wl,--entry,entry -o $@ \
	    tools/console/g7console.c tools/console/display_update.c \
	    -lntdll -luser32 -ladvapi32 -lbcrypt -lnewdev -lwintrust -lcrypt32 $(LIBS)

.PHONY: lab-x64
lab-x64: build/g7pnp-x64.exe build/x64/G7REPORT.EXE build/x64/G7WORK.EXE build/x64/G7INPUT.EXE

build/x64/G7WORK.EXE: tools/g7work.c
build/x64/G7INPUT.EXE: tools/g7input.c
build/x64/G7WORK.EXE build/x64/G7INPUT.EXE:
	mkdir -p build/x64
	$(CC64) $(FLAGS) -Wl,--entry,entry -o $@ $< -lntdll -luser32 -lgdi32 -lkernel32

build/x64/G7REPORT.EXE: tools/g7report.c include/gxp.h include/gxp_boards.h
	mkdir -p build/x64
	$(CC64) $(FLAGS) -Iinclude -Wl,--entry,entry -o $@ $< -lntdll -luser32 -ladvapi32 -lkernel32

# Share a single NT6 payload across disposable Vista through 8.1 guests.
.PHONY: desktop-x64 drivers-x64 bridge-x64 smc-x64 wifi-x64 graphics-x64 network-x64
desktop-x64: lab-x64 bridge-x64 smc-x64 wifi-x64 graphics-x64
drivers-x64: desktop-x64 network-x64
bridge-x64 smc-x64 wifi-x64 graphics-x64 network-x64:
	$(MAKE) -C drivers/$(@:-x64=) all

# XDDM is an opt-in Win7 VM test. Keep the shared NT6 bundle on inbox display.
.PHONY: vbe-x64
vbe-x64: graphics-x64
	$(MAKE) -C drivers/graphics/vbe all
	$(MAKE) -C drivers/graphics/vbe/dll all

.PHONY: glass-x64
glass-x64: build/x64/G7GLASS.EXE

build/x64/G7GLASS.EXE: tools/aero/glass.c
	mkdir -p build/x64
	$(CC64) $(FLAGS) -Wl,--entry,entry -o $@ $< -ldwmapi -luxtheme -lgdi32 -luser32 -lkernel32

.PHONY: aero-x64
aero-x64: glass-x64
	$(MAKE) -C tools/d3dprobe CC="$(CC64)" all
	$(MAKE) -C tools/d3d11 CC64="$(CC64)" all

# Keep the experimental Win7 KMD and its WDK dependency out of the NT6 bundle.
.PHONY: wddm-x64
wddm-x64: graphics-x64 aero-x64 build/x64/D3DCHECK.EXE
	$(MAKE) -C tools/wddmcheck CC="$(CC64)" all
	$(MAKE) -C drivers/graphics/wddm all

# Stream individual DDI bring-up results even if an experimental driver stalls.
build/x64/D3DCHECK.EXE: drivers/graphics/wddm/d3dcheck.c drivers/graphics/wddm/draw_verify.inc
	mkdir -p build/x64
	$(CC64) $(FLAGS) -std=c99 -Wpedantic -Wshadow -fno-builtin -fno-stack-protector \
	  -fno-tree-loop-distribute-patterns -DWINVER=0x0601 -D_WIN32_WINNT=0x0601 \
	  -DWIN32_LEAN_AND_MEAN -Wl,--entry,entry,--dynamicbase,--nxcompat -s \
	  -o $@ $< -lkernel32 -luser32 -lgdi32
