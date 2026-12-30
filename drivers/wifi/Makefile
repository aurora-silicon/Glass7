# Glass7 native x64 (NT 6.0-6.3) Wi-Fi Picker, Scan & DHCP Status Utility
# Callable via: make -C drivers/wifi
# Produces:     ../../build/x64/G7WIFI.EXE

ifeq ($(origin CC),default)
CC := x86_64-w64-mingw32-gcc
endif
OBJDUMP ?= x86_64-w64-mingw32-objdump
HOST_CC ?= cc
PYTHON  ?= python3

OUT      ?= ../../build/x64/G7WIFI.EXE
TEST_DIR ?= $(abspath ../../build/test/wifi)

# Kernel bridge headers owned by Glass7 kernel bridge (include/gxp.h and
# drivers/bridge/wifi_abi.h). Can be overridden via GXP_INCDIR / WIFI_ABI_INCDIR
# only for isolated interim builds prior to kernel bridge landing.
GXP_INCDIR      ?= ../../include
WIFI_ABI_INCDIR ?= ../bridge

GXP_HDR      := $(GXP_INCDIR)/gxp.h
WIFI_ABI_HDR := $(WIFI_ABI_INCDIR)/wifi_abi.h

USER_SRCS := g7wifi.c wifi_logic.c bridge.c dhcp_status.c cli_modes.c tray.c traytest.c radiotest.c
USER_HDRS := wifi_logic.h bridge.h dhcp_status.h cli_modes.h tray.h traytest.h radiotest.h

USER_CFLAGS := -std=c99 -Os \
               -Wall -Wextra -Werror \
               -fno-ident -fno-stack-protector -fno-builtin \
               -fno-tree-loop-distribute-patterns \
               -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -DWIN32_LEAN_AND_MEAN \
               -I"$(GXP_INCDIR)" -I"$(WIFI_ABI_INCDIR)" -I.

USER_LDFLAGS := -mwindows -s -nostdlib \
                -Wl,--subsystem,windows:6.0 \
                -Wl,--major-os-version,6,--minor-os-version,0 \
                -Wl,--major-subsystem-version,6,--minor-subsystem-version,0 \
                -Wl,--no-insert-timestamp \
                -Wl,--enable-reloc-section,--dynamicbase,--nxcompat,--disable-high-entropy-va \
                -Wl,-e,WinMainCRTStartup

USER_LIBS := -lkernel32 -luser32 -lgdi32 -lshell32 -liphlpapi

.PHONY: all check-headers verify test clean

all: $(OUT)

check-headers:
	@if [ ! -f "$(GXP_HDR)" ] || [ ! -f "$(WIFI_ABI_HDR)" ]; then \
		echo "ERROR: Missing Glass7 kernel bridge ABI headers:"; \
		echo "  Expected: $(GXP_HDR)"; \
		echo "  Expected: $(WIFI_ABI_HDR)"; \
		echo "Ensure the Glass7 kernel bridge headers are present, or pass GXP_INCDIR/WIFI_ABI_INCDIR."; \
		exit 1; \
	fi

$(OUT): check-headers $(USER_SRCS) $(USER_HDRS) Makefile
	mkdir -p "$(dir $(OUT))"
	$(CC) $(USER_CFLAGS) $(USER_SRCS) -o "$(OUT).tmp" $(USER_LDFLAGS) $(USER_LIBS)
	mv -f "$(OUT).tmp" "$(OUT)"

verify: $(OUT) verify_wifi_x64.py
	mkdir -p "$(TEST_DIR)"
	$(PYTHON) -B verify_wifi_x64.py \
		--exe "$(OUT)" \
		--cc "$(CC)" \
		--objdump "$(OBJDUMP)" \
		--gxp-incdir "$(GXP_INCDIR)" \
		--wifi-abi-incdir "$(WIFI_ABI_INCDIR)" \
		--report "$(TEST_DIR)/pe-verify-report.json"

test: check-headers e2e_host_test.c bridge.c wifi_logic.c dhcp_status.c cli_modes.c radiotest.c $(USER_HDRS) test_inc/windows.h test_inc/iphlpapi.h Makefile
	mkdir -p "$(TEST_DIR)"
	$(HOST_CC) -std=c99 -O2 -Wall -Wextra -Werror \
		-DG7_WIFI_HOST_TEST -I./test_inc -I"$(GXP_INCDIR)" -I"$(WIFI_ABI_INCDIR)" -I. \
		e2e_host_test.c bridge.c wifi_logic.c dhcp_status.c cli_modes.c radiotest.c \
		-o "$(TEST_DIR)/e2e_host_test"
	"$(TEST_DIR)/e2e_host_test" --report "$(TEST_DIR)/e2e-host-report.json"

clean:
	rm -f "$(OUT)" "$(OUT).tmp"
