/* Inventory the guest's present PCI devices. Never emit instance paths. */
#define WINVER 0x0600
#define _WIN32_WINNT 0x0600
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>

static void emit(const char *s) {
    DWORD done, n = (DWORD)lstrlenA(s);
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), s, n, &done, NULL) || done != n)
        ExitProcess(2);
}

static void hex(char *out, DWORD value, unsigned count) {
    while (count) {
        out[--count] = "0123456789ABCDEF"[value & 15];
        value >>= 4;
    }
}

static BOOL field(HDEVINFO set, SP_DEVINFO_DATA *dev, DWORD prop, DWORD *value) {
    DWORD type, bytes;
    return SetupDiGetDeviceRegistryPropertyA(set, dev, prop, &type,
                (BYTE *)value, sizeof(*value), &bytes)
        && type == REG_DWORD && bytes == sizeof(*value);
}

void entry(void) {
    HDEVINFO set = SetupDiGetClassDevsA(NULL, "PCI", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) {
        emit("Cannot enumerate PCI devices\r\n");
        ExitProcess(1);
    }
    DWORD index = 0, failures = 0;
    SP_DEVINFO_DATA dev;
    dev.cbSize = sizeof(dev);
    emit("PCI BDF status   problem\r\n");
    while (SetupDiEnumDeviceInfo(set, index, &dev)) {
        char row[] = "??:??.? ???????? ????????\r\n";
        DWORD bus, addr;
        ULONG status, problem;
        ++index;
        if (field(set, &dev, SPDRP_BUSNUMBER, &bus) && bus <= 0xff &&
            field(set, &dev, SPDRP_ADDRESS, &addr) && HIWORD(addr) <= 31 && LOWORD(addr) <= 7) {
            hex(row, bus, 2);
            hex(row + 3, HIWORD(addr), 2);
            hex(row + 6, LOWORD(addr), 1);
        } else {
            ++failures;
        }
        if (CM_Get_DevNode_Status(&status, &problem, dev.DevInst, 0) == CR_SUCCESS) {
            hex(row + 8, status, 8);
            hex(row + 17, (status & DN_HAS_PROBLEM) ? problem : 0, 8);
        } else {
            ++failures;
        }
        emit(row);
    }
    if (GetLastError() != ERROR_NO_MORE_ITEMS || !index)
        ++failures;
    SetupDiDestroyDeviceInfoList(set);
    emit(failures ? "Inventory incomplete\r\n" : "Enumeration complete\r\n");
    ExitProcess(failures ? 1 : 0);
}
