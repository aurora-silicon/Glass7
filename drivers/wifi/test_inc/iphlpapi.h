/*
 * Host-emulation-only minimal IP Helper header used exclusively by
 * e2e_host_test.c when compiling dhcp_status.c with -DG7_WIFI_HOST_TEST.
 * Production x64 builds compile against MinGW-w64's real <iphlpapi.h>.
 */
#ifndef GLASS7_WIFI_TEST_IPHLPAPI_H
#define GLASS7_WIFI_TEST_IPHLPAPI_H

#include <windows.h>

#define MAX_ADAPTER_DESCRIPTION_LENGTH 128
#define MAX_ADAPTER_NAME_LENGTH        256
#define MAX_ADAPTER_ADDRESS_LENGTH     8
#define MAX_INTERFACE_NAME_LEN         256
#define MAXLEN_PHYSADDR                8
#define MAXLEN_IFDESCR                 256

#define MIB_IF_TYPE_OTHER              1u
#define MIB_IF_TYPE_ETHERNET           6u
#define MIB_IF_TYPE_PPP                23u
#define MIB_IF_TYPE_LOOPBACK           24u
#define IF_TYPE_IEEE80211              71u
#define IF_TYPE_TUNNEL                 131u

#define IF_OPER_STATUS_NON_OPERATIONAL 0u
#define IF_OPER_STATUS_UNREACHABLE     1u
#define IF_OPER_STATUS_DISCONNECTED    2u
#define IF_OPER_STATUS_CONNECTING      3u
#define IF_OPER_STATUS_CONNECTED       4u
#define IF_OPER_STATUS_OPERATIONAL     5u

typedef struct {
    char String[16];
} IP_ADDRESS_STRING, IP_MASK_STRING;

typedef struct _IP_ADDR_STRING {
    struct _IP_ADDR_STRING *Next;
    IP_ADDRESS_STRING IpAddress;
    IP_MASK_STRING IpMask;
    DWORD Context;
} IP_ADDR_STRING, *PIP_ADDR_STRING;

typedef struct _IP_ADAPTER_INFO {
    struct _IP_ADAPTER_INFO *Next;
    DWORD ComboIndex;
    char AdapterName[MAX_ADAPTER_NAME_LENGTH + 4];
    char Description[MAX_ADAPTER_DESCRIPTION_LENGTH + 4];
    UINT AddressLength;
    BYTE Address[MAX_ADAPTER_ADDRESS_LENGTH];
    DWORD Index;
    UINT Type;
    UINT DhcpEnabled;
    PIP_ADDR_STRING CurrentIpAddress;
    IP_ADDR_STRING IpAddressList;
    IP_ADDR_STRING GatewayList;
    IP_ADDR_STRING DhcpServer;
    BOOL HaveWins;
    IP_ADDR_STRING PrimaryWinsServer;
    IP_ADDR_STRING SecondaryWinsServer;
    int64_t LeaseObtained;
    int64_t LeaseExpires;
} IP_ADAPTER_INFO, *PIP_ADAPTER_INFO;

typedef struct _IP_PER_ADAPTER_INFO {
    UINT AutoconfigEnabled;
    UINT AutoconfigActive;
    PIP_ADDR_STRING CurrentDnsServer;
    IP_ADDR_STRING DnsServerList;
} IP_PER_ADAPTER_INFO, *PIP_PER_ADAPTER_INFO;

typedef struct _MIB_IFROW {
    uint16_t wszName[MAX_INTERFACE_NAME_LEN];
    DWORD dwIndex;
    DWORD dwType;
    DWORD dwMtu;
    DWORD dwSpeed;
    DWORD dwPhysAddrLen;
    BYTE bPhysAddr[MAXLEN_PHYSADDR];
    DWORD dwAdminStatus;
    DWORD dwOperStatus;
    DWORD dwLastChange;
    DWORD dwInOctets;
    DWORD dwInUcastPkts;
    DWORD dwInNUcastPkts;
    DWORD dwInDiscards;
    DWORD dwInErrors;
    DWORD dwInUnknownProtos;
    DWORD dwOutOctets;
    DWORD dwOutUcastPkts;
    DWORD dwOutNUcastPkts;
    DWORD dwOutDiscards;
    DWORD dwOutErrors;
    DWORD dwOutQLen;
    DWORD dwDescrLen;
    BYTE bDescr[MAXLEN_IFDESCR];
} MIB_IFROW, *PMIB_IFROW;

ULONG GetAdaptersInfo(PIP_ADAPTER_INFO AdapterInfo, PULONG SizePointer);
DWORD GetIfEntry(PMIB_IFROW pIfRow);
DWORD GetPerAdapterInfo(ULONG IfIndex, PIP_PER_ADAPTER_INFO pPerAdapterInfo, PULONG pOutBufLen);

#endif /* GLASS7_WIFI_TEST_IPHLPAPI_H */
