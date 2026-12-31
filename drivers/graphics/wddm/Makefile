# Lab-only Win7 x64 build. Supply matching, unmodified Microsoft WDK and SDK roots.
KIT_VERSION ?= 10.0.26100.0
WDK ?= $(KITS)
SDK ?= $(KITS)
KM = $(WDK)/Include/$(KIT_VERSION)/km
SHARED = $(SDK)/Include/$(KIT_VERSION)
LIB = $(WDK)/Lib/$(KIT_VERSION)/km/x64
CLANG ?= clang
LINKER ?= lld-link
WINDRES ?= x86_64-w64-mingw32-windres
OUT ?= ../../../build/x64/wddm$(if $(filter 1,$(PANEL)),-panel)
TARGET = --target=x86_64-pc-windows-msvc -std=c11 -fms-compatibility-version=19.40 \
         -ffreestanding -fms-extensions -fno-builtin -O2 -Wall -Werror
# Win7 requires ExAllocatePoolWithTag. ExAllocatePool2 needs Windows 10.
KFLAGS = $(TARGET) -mno-red-zone -mno-sse -mno-mmx -mno-avx -funwind-tables \
         -Wno-deprecated-declarations -Wno-pragma-pack -Wno-ignored-attributes \
         -Wno-unknown-pragmas -Wno-nonportable-include-path -Wno-microsoft-anon-tag \
         -Wno-microsoft-enum-value -D_AMD64_=1 -D_KERNEL_MODE=1 \
         -DNTDDI_VERSION=0x06010000 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 \
         -DDXGKDDI_INTERFACE_VERSION=DXGKDDI_INTERFACE_VERSION_WIN7 \
         -isystem "$(KM)" -isystem "$(WDK)/Include/$(KIT_VERSION)/shared" \
         -isystem "$(SHARED)/shared" -isystem "$(KM)/crt" -isystem "$(SHARED)/um"
ifeq ($(PANEL),1)
KFLAGS += -DG7_PANEL
endif
ifeq ($(QEMU_TRACE),1)
KFLAGS += -DG7_QEMU_TRACE
OBJECT := trace.obj
else
OBJECT := miniport.obj
endif

.PHONY: all check-kit
all: $(OUT)/g7w11.sys $(OUT)/g7umd.dll

check-kit:
	@test -f "$(KM)/dispmprt.h" && test -f "$(LIB)/displib.lib" && test -f "$(SHARED)/shared/d3dukmdt.h" || \
	  { echo 'Set KITS or WDK and SDK to matching kit roots. See README.md.' >&2; exit 1; }
	mkdir -p "$(OUT)"

$(OUT)/$(OBJECT): miniport.c modes.inc memory.inc present.inc raster.inc dispatch.inc Makefile | check-kit
	$(CLANG) $(KFLAGS) -c "$<" -o "$@"

$(OUT)/driver.res: driver.rc Makefile | check-kit
	$(WINDRES) -O res "$<" "$@"

# Always relink when switching trace profiles.
.PHONY: force
$(OUT)/g7w11.sys: $(OUT)/$(OBJECT) $(OUT)/driver.res force
	$(LINKER) /driver /machine:x64 /subsystem:native,6.01 /version:6.01 /entry:GsDriverEntry \
	  /nodefaultlib /brepro /libpath:"$(LIB)" /out:"$@" $(filter-out force,$^) \
	  displib.lib ntoskrnl.lib hal.lib BufferOverflowK.lib no_cfg_support.lib

$(OUT)/g7umd.dll: umd.c Makefile | check-kit
	$(CLANG) $(TARGET) -c "$<" -o "$(OUT)/umd.obj"
	$(LINKER) /dll /machine:x64 /noentry /nodefaultlib /brepro /subsystem:windows,6.01 \
	  /out:"$@" "$(OUT)/umd.obj"
