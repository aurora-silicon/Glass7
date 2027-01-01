# Glass7 Windows 7 SP1 x64 OpenGL Installable Client Driver (g7ogl.dll).
# Freestanding PE32+ DLL linking strictly against Win7-guaranteed ntdll.dll (ntdllp.lib).

KIT_VERSION ?= 10.0.26100.0
WDK ?= $(KITS)
SDK ?= $(KITS)
UM_LIB = $(WDK)/Lib/$(KIT_VERSION)/um/x64

CLANG ?= clang
LINKER ?= lld-link
READOBJ ?= llvm-readobj
OUT ?= ../../../build/x64/opengl

TARGET = --target=x86_64-pc-windows-msvc -std=c11 -fms-compatibility-version=19.40 \
         -ffreestanding -fms-extensions -fno-builtin -O2 -Wall -Werror

UFLAGS = $(TARGET) -funwind-tables \
         -Wno-deprecated-declarations -Wno-pragma-pack -Wno-ignored-attributes \
         -Wno-unknown-pragmas -Wno-nonportable-include-path -Wno-microsoft-anon-tag \
         -Wno-microsoft-enum-value -D_AMD64_=1 -DWIN32_LEAN_AND_MEAN \
         -DNTDDI_VERSION=0x06010000 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 \
         -I. -I../wddm \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/um" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/shared" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/km" \
         -isystem "$(SDK)/Include/$(KIT_VERSION)/um" \
         -isystem "$(SDK)/Include/$(KIT_VERSION)/shared" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/km/crt"

.PHONY: all check-kit verify clean

all: $(OUT)/g7ogl.dll

check-kit:
	@test -f "$(WDK)/Include/$(KIT_VERSION)/shared/gldrv.h" && \
	  test -f "$(UM_LIB)/ntdllp.lib" || \
	  { echo 'g7ogl.dll build requires WDK gldrv.h and um/x64/ntdllp.lib (set KITS).' >&2; exit 1; }
	mkdir -p "$(OUT)"

$(OUT)/g7ogl.obj: g7ogl.c ../wddm/accel2d_abi.h ../wddm/render_cmd.h ../../../include/gxp.h Makefile | check-kit
	$(CLANG) $(UFLAGS) -c g7ogl.c -o "$@"

$(OUT)/g7ogl.dll: $(OUT)/g7ogl.obj g7ogl.def Makefile | check-kit
	$(LINKER) /dll /machine:x64 /entry:DllMain /nodefaultlib /noimplib /brepro \
	  /def:g7ogl.def /subsystem:windows,6.00 /version:6.00 \
	  /libpath:"$(UM_LIB)" /out:"$@" \
	  "$(OUT)/g7ogl.obj" ntdllp.lib

verify: $(OUT)/g7ogl.dll
	$(READOBJ) --file-headers --coff-exports --coff-imports "$(OUT)/g7ogl.dll"

clean:
	rm -f "$(OUT)/g7ogl.obj" "$(OUT)/g7ogl.dll"
