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
