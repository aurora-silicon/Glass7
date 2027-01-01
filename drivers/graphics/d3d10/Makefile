# Glass7 Windows 7 SP1 x64 WDDM 1.1 Direct3D 10 / 10.1 / 11 & DXGI UMD (g7umd10.dll).
# Freestanding PE32+ DLL linking only Win7-guaranteed ntdll.dll (via WDK ntdllp.lib).

KIT_VERSION ?= 10.0.26100.0
WDK ?= $(KITS)
SDK ?= $(KITS)
UM_LIB = $(WDK)/Lib/$(KIT_VERSION)/um/x64

CLANG ?= clang
LINKER ?= lld-link
READOBJ ?= llvm-readobj
OUT ?= ../../../build/x64/d3d10

TARGET = --target=x86_64-pc-windows-msvc -std=c11 -fms-compatibility-version=19.40 \
         -ffreestanding -fms-extensions -fno-builtin -O2 -Wall -Werror

UFLAGS = $(TARGET) -funwind-tables \
         -Wno-deprecated-declarations -Wno-pragma-pack -Wno-ignored-attributes \
         -Wno-unknown-pragmas -Wno-nonportable-include-path -Wno-microsoft-anon-tag \
         -Wno-microsoft-enum-value -D_AMD64_=1 -DWIN32_LEAN_AND_MEAN \
         -DNTDDI_VERSION=0x06010000 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 \
         -DD3D_UMD_INTERFACE_VERSION=D3D_UMD_INTERFACE_VERSION_WIN7 \
         -DD3D10DDI_MINOR_HEADER_VERSION=2 -DD3D11DDI_MINOR_HEADER_VERSION=2 \
         -I. -I../wddm \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/um" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/shared" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/km" \
         -isystem "$(SDK)/Include/$(KIT_VERSION)/um" \
         -isystem "$(SDK)/Include/$(KIT_VERSION)/shared" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/km/crt"

.PHONY: all check-kit verify clean

all: $(OUT)/g7umd10.dll

check-kit:
	@test -f "$(WDK)/Include/$(KIT_VERSION)/um/d3d10umddi.h" && \
	  test -f "$(UM_LIB)/ntdllp.lib" || \
	  { echo 'g7umd10.dll build requires WDK d3d10umddi.h and um/x64/ntdllp.lib (set KITS).' >&2; exit 1; }
	mkdir -p "$(OUT)"

$(OUT)/dxbc_decode.obj: dxbc_decode.c dxbc_decode.h Makefile | check-kit
	$(CLANG) $(UFLAGS) -c dxbc_decode.c -o "$@"

$(OUT)/g7umd10.obj: g7umd10.c dxbc_decode.h ../wddm/render_cmd.h ../wddm/accel2d_abi.h Makefile | check-kit
	$(CLANG) $(UFLAGS) -c g7umd10.c -o "$@"

$(OUT)/g7umd10.dll: $(OUT)/g7umd10.obj $(OUT)/dxbc_decode.obj g7umd10.def Makefile | check-kit
	$(LINKER) /dll /machine:x64 /entry:DllMain /nodefaultlib /noimplib /brepro \
	  /def:g7umd10.def /subsystem:windows,6.00 /version:6.00 \
	  /libpath:"$(UM_LIB)" /out:"$@" \
	  "$(OUT)/g7umd10.obj" "$(OUT)/dxbc_decode.obj" ntdllp.lib

verify: $(OUT)/g7umd10.dll
	$(READOBJ) --file-headers --coff-exports --coff-imports "$(OUT)/g7umd10.dll"

clean:
	rm -f "$(OUT)/dxbc_decode.obj" "$(OUT)/g7umd10.obj" "$(OUT)/g7umd10.dll"
