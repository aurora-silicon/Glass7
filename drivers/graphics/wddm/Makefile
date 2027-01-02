# Lab-only NT 6.0-6.3 (Vista SP2 / Win7 SP1 / Win8.1) x64 build. Supply matching, unmodified Microsoft WDK and SDK roots.
KIT_VERSION ?= 10.0.26100.0
WDK ?= $(KITS)
SDK ?= $(KITS)
KM = $(WDK)/Include/$(KIT_VERSION)/km
SHARED = $(SDK)/Include/$(KIT_VERSION)
LIB = $(WDK)/Lib/$(KIT_VERSION)/km/x64
CLANG ?= clang
LINKER ?= lld-link
WINDRES ?= x86_64-w64-mingw32-windres
MINGW_GCC ?= x86_64-w64-mingw32-gcc
OUT ?= ../../../build/x64/wddm$(if $(filter 1,$(PANEL)),-panel)$(if $(filter 1,$(PS20)),-ps20)
TARGET = --target=x86_64-pc-windows-msvc -std=c11 -fms-compatibility-version=19.40 \
         -ffreestanding -fms-extensions -fno-builtin -O2 -Wall -Werror
# NT 6.0-6.3 requires ExAllocatePoolWithTag. ExAllocatePool2 needs Windows 10.
KFLAGS = $(TARGET) -mno-red-zone -mno-sse -mno-mmx -mno-avx -funwind-tables \
         -Wno-deprecated-declarations -Wno-pragma-pack -Wno-ignored-attributes \
         -Wno-unknown-pragmas -Wno-nonportable-include-path -Wno-microsoft-anon-tag \
         -Wno-microsoft-enum-value -D_AMD64_=1 -D_KERNEL_MODE=1 \
         -DNTDDI_VERSION=0x06000200 -D_WIN32_WINNT=0x0600 -DWINVER=0x0600 \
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

.PHONY: all probes out-dir check-kit
all: $(OUT)/g7w11.sys $(OUT)/g7umd.dll
probes: $(OUT)/d3dcheck.exe $(OUT)/g7soak.exe $(OUT)/g73d_bench.exe

out-dir:
	mkdir -p "$(OUT)"

check-kit: out-dir
	@test -f "$(KM)/dispmprt.h" && test -f "$(LIB)/displib.lib" && test -f "$(SHARED)/shared/d3dukmdt.h" || \
	  { echo 'Set KITS or WDK and SDK to matching kit roots. See README.md.' >&2; exit 1; }

$(OUT)/$(OBJECT): miniport.c modes.inc memory.inc present.inc raster.inc dispatch.inc triangle_escape.inc triangle.h render_cmd.h accel2d_abi.h kmd_render3d.inc render3d_abi.h g7_disp_helpers.h Makefile | check-kit
	$(CLANG) $(KFLAGS) -c "$<" -o "$@"

$(OUT)/driver.res: driver.rc Makefile | check-kit
	$(WINDRES) -O res "$<" "$@"

# Always relink when switching trace profiles.
.PHONY: force
$(OUT)/g7w11.sys: $(OUT)/$(OBJECT) $(OUT)/driver.res force
	$(LINKER) /driver /machine:x64 /subsystem:native,6.00 /version:6.00 /entry:GsDriverEntry \
	  /nodefaultlib /brepro /libpath:"$(LIB)" /out:"$@" $(filter-out force,$^) \
	  displib.lib ntoskrnl.lib hal.lib BufferOverflowK.lib no_cfg_support.lib

UM_LIB = $(WDK)/Lib/$(KIT_VERSION)/um/x64
UFLAGS = $(TARGET) -funwind-tables \
         -Wno-deprecated-declarations -Wno-pragma-pack -Wno-ignored-attributes \
         -Wno-unknown-pragmas -Wno-nonportable-include-path -Wno-microsoft-anon-tag \
         -Wno-microsoft-enum-value -D_AMD64_=1 -DWIN32_LEAN_AND_MEAN \
         -DNTDDI_VERSION=0x06000200 -D_WIN32_WINNT=0x0600 -DWINVER=0x0600 \
         -DDIRECT3D_VERSION=0x0900 \
         -DD3D_UMD_INTERFACE_VERSION=D3D_UMD_INTERFACE_VERSION_WIN7 \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/um" \
         -isystem "$(WDK)/Include/$(KIT_VERSION)/shared" \
         -isystem "$(SHARED)/um" -isystem "$(SHARED)/shared" -isystem "$(KM)/crt"

ifeq ($(PS20),1)
KFLAGS += -DG7_LAB_TRIANGLE
UFLAGS += -DG7_LAB_PS20
ifeq ($(SM3),1)
UFLAGS += -DG7_ENABLE_SM3_CAPS
endif
$(OUT)/g7umd.dll: umd_ps.inc umd_sm2.h umd_sm2.inc umd_depth.inc umd_triangle.inc triangle.h umd_lower.inc render_cmd.h accel2d_abi.h umd_render3d.inc render3d_abi.h
endif

$(OUT)/g7umd.dll: umd.c umd_kmd.h umd_caps.inc umd_resource.inc umd_raster.inc Makefile | check-kit
	@(test -f "$(WDK)/Include/$(KIT_VERSION)/um/d3dumddi.h" || test -f "$(SHARED)/um/d3dumddi.h") && \
	  test -f "$(UM_LIB)/ntdllp.lib" || \
	  { echo 'UMD build requires WDK d3dumddi.h and um/x64/ntdllp.lib.' >&2; exit 1; }
	$(CLANG) $(UFLAGS) -c umd.c -o "$(OUT)/umd.obj"
	$(LINKER) /dll /machine:x64 /entry:DllMain /nodefaultlib /noimplib /brepro \
	  /subsystem:windows,6.00 /version:6.00 /libpath:"$(UM_LIB)" /out:"$@" \
	  "$(OUT)/umd.obj" ntdllp.lib

PROBE_FLAGS = -Os -Wall -Wextra -Werror -ffreestanding -fno-builtin \
              -fno-stack-protector -fno-ident -fno-tree-loop-distribute-patterns \
              -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN
PROBE_LDFLAGS = -nostdlib -s -Wl,--entry,entry -Wl,--subsystem,console:6.0 \
                -Wl,--major-os-version,6,--minor-os-version,0 \
                -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
                -Wl,--no-insert-timestamp \
                -Wl,--dynamicbase,--nxcompat,--disable-high-entropy-va,--enable-reloc-section \
                -lkernel32 -luser32 -lgdi32

$(OUT)/d3dcheck.exe: d3dcheck.c draw_verify.inc Makefile | out-dir
	$(MINGW_GCC) -std=c99 -Wpedantic -Wshadow $(PROBE_FLAGS) "$<" -o "$@" $(PROBE_LDFLAGS)

$(OUT)/g7soak.exe: g7soak.c Makefile | out-dir
	$(MINGW_GCC) -std=c11 $(PROBE_FLAGS) "$<" -o "$@" $(PROBE_LDFLAGS)

$(OUT)/g73d_bench.exe: g73d_bench.c Makefile | out-dir
	$(MINGW_GCC) -std=c11 $(PROBE_FLAGS) "$<" -o "$@" $(PROBE_LDFLAGS)
