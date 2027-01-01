/*
 * Self-contained NT 6.0 - 6.3 (Windows Vista / 7 / 8.1 AMD64) NDIS 6.0
 * miniport ABI header for Glass7 (g7net.sys).
 *
 * Uses strictly documented NDIS 6.0 (Windows Vista RTM baseline) NDIS.SYS
 * exports and structures. Avoids MinGW-w64's legacy ddk/ndis.h NDIS 5-only
 * definitions while asserting exact WDK AMD64 struct sizes and field offsets
 * at compile time. Zero GlassXP / Glass9x / CRT dependencies.
 */
#ifndef GLASS7_NDIS6_ABI_H
#define GLASS7_NDIS6_ABI_H

#ifndef _AMD64_
#define _AMD64_ 1
#endif

#ifndef NDIS_SUPPORT_NDIS6
#define NDIS_SUPPORT_NDIS6 1
#endif

#ifdef G7NET_USE_WDK
#ifndef NDIS_MINIPORT_DRIVER
#define NDIS_MINIPORT_DRIVER 1
#endif
#ifndef NDIS60_MINIPORT
#define NDIS60_MINIPORT 1
#endif
#include <ndis.h>
#ifndef PCI_WHICHSPACE_CONFIG
#define PCI_WHICHSPACE_CONFIG 0u
#endif
#if defined(__clang__) && defined(_AMD64_)
static __inline__ UCHAR g7_inb(USHORT port) {
    UCHAR v;
    __asm__ __volatile__("inb %w1, %b0" : "=a"(v) : "Nd"(port));
    return v;
}
static __inline__ USHORT g7_inw(USHORT port) {
    USHORT v;
    __asm__ __volatile__("inw %w1, %w0" : "=a"(v) : "Nd"(port));
    return v;
}
static __inline__ ULONG g7_inl(USHORT port) {
    ULONG v;
    __asm__ __volatile__("inl %w1, %k0" : "=a"(v) : "Nd"(port));
    return v;
}
static __inline__ VOID g7_outl(USHORT port, ULONG v) {
    __asm__ __volatile__("outl %k0, %w1" :: "a"(v), "Nd"(port));
}
#undef READ_PORT_UCHAR
#undef READ_PORT_USHORT
#undef READ_PORT_ULONG
#undef WRITE_PORT_ULONG
#define READ_PORT_UCHAR(p)     g7_inb((USHORT)(ULONG_PTR)(p))
#define READ_PORT_USHORT(p)    g7_inw((USHORT)(ULONG_PTR)(p))
#define READ_PORT_ULONG(p)     g7_inl((USHORT)(ULONG_PTR)(p))
#define WRITE_PORT_ULONG(p, v) g7_outl((USHORT)(ULONG_PTR)(p), (ULONG)(v))
#endif
#else
#include <ddk/ntddk.h>
#include <ntddndis.h>

#ifndef NDISAPI
#define NDISAPI DECLSPEC_IMPORT
#endif

#ifndef PCI_WHICHSPACE_CONFIG
#define PCI_WHICHSPACE_CONFIG 0u
#endif

#ifndef RTL_SIZEOF_THROUGH_FIELD
#define RTL_SIZEOF_THROUGH_FIELD(type, field) \
    (__builtin_offsetof(type, field) + sizeof(((type *)0)->field))
#endif

typedef unsigned int     UINT, *PUINT;
typedef PVOID            NDIS_HANDLE, *PNDIS_HANDLE;
typedef int              NDIS_STATUS, *PNDIS_STATUS;
typedef PHYSICAL_ADDRESS NDIS_PHYSICAL_ADDRESS, *PNDIS_PHYSICAL_ADDRESS;
typedef UNICODE_STRING   NDIS_STRING, *PNDIS_STRING;

/* NDIS 6.0 status codes (Vista NT 6.0+ baseline) */
#define NDIS_STATUS_SUCCESS                   ((NDIS_STATUS)0x00000000L)
#define NDIS_STATUS_PENDING                   ((NDIS_STATUS)0x00000103L)
#define NDIS_STATUS_NOT_ACCEPTED              ((NDIS_STATUS)0x00010003L)
#define NDIS_STATUS_MEDIA_CONNECT             ((NDIS_STATUS)0x4001000BL)
#define NDIS_STATUS_MEDIA_DISCONNECT          ((NDIS_STATUS)0x4001000CL)
#define NDIS_STATUS_LINK_STATE                ((NDIS_STATUS)0x40010017L)
#define NDIS_STATUS_FAILURE                   ((NDIS_STATUS)0xC0000001L)
#define NDIS_STATUS_RESOURCES                 ((NDIS_STATUS)0xC000009AL)
#define NDIS_STATUS_NOT_SUPPORTED             ((NDIS_STATUS)0xC00000BBL)
#define NDIS_STATUS_BAD_VERSION               ((NDIS_STATUS)0xC0010004L)
#define NDIS_STATUS_ADAPTER_NOT_FOUND         ((NDIS_STATUS)0xC0010006L)
#define NDIS_STATUS_DEVICE_FAILED             ((NDIS_STATUS)0xC0010008L)
#define NDIS_STATUS_MULTICAST_FULL            ((NDIS_STATUS)0xC0010009L)
#define NDIS_STATUS_REQUEST_ABORTED           ((NDIS_STATUS)0xC001000CL)
#define NDIS_STATUS_RESET_IN_PROGRESS         ((NDIS_STATUS)0xC001000DL)
#define NDIS_STATUS_INVALID_PACKET            ((NDIS_STATUS)0xC001000FL)
#define NDIS_STATUS_INVALID_LENGTH            ((NDIS_STATUS)0xC0010014L)
#define NDIS_STATUS_INVALID_DATA              ((NDIS_STATUS)0xC0010015L)
#define NDIS_STATUS_BUFFER_TOO_SHORT          ((NDIS_STATUS)0xC0010016L)
#define NDIS_STATUS_INVALID_OID               ((NDIS_STATUS)0xC0010017L)
#define NDIS_STATUS_UNSUPPORTED_MEDIA         ((NDIS_STATUS)0xC0010019L)
#define NDIS_STATUS_MEDIA_DISCONNECTED        ((NDIS_STATUS)0xC023001FL)
#define NDIS_STATUS_PAUSED                    ((NDIS_STATUS)0xC023002AL)

/* NDIS 6.0 revision constants */
#define NDIS_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1              1u
#define NDIS_MINIPORT_INIT_PARAMETERS_REVISION_1                     1u
#define NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1     1u
#define NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1          1u
#define NDIS_MINIPORT_INTERRUPT_REVISION_1                           1u
#define NDIS_SG_DMA_DESCRIPTION_REVISION_1                           1u
#define NDIS_OID_REQUEST_REVISION_1                                  1u
#define NDIS_STATUS_INDICATION_REVISION_1                            1u
#define NDIS_CONFIGURATION_OBJECT_REVISION_1                         1u
#define NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1                   1u

/* NDIS 6.0 registration attribute flags */
#define NDIS_MINIPORT_ATTRIBUTES_HARDWARE_DEVICE                     0x00000001u
#define NDIS_MINIPORT_ATTRIBUTES_NDIS_WDM                            0x00000002u
#define NDIS_MINIPORT_ATTRIBUTES_SURPRISE_REMOVE_OK                  0x00000004u
#define NDIS_MINIPORT_ATTRIBUTES_NO_HALT_ON_SUSPEND                  0x00000020u
#define NDIS_MINIPORT_ATTRIBUTES_BUS_MASTER                          0x00000040u

/* NDIS 6.0 SG DMA flags */
#define NDIS_SG_DMA_64_BIT_ADDRESS                                   0x00000001u

/* NDIS 6.0 send / receive / return flags */
#define NDIS_SEND_FLAGS_DISPATCH_LEVEL                               0x00000001u
#define NDIS_SEND_COMPLETE_FLAGS_DISPATCH_LEVEL                      0x00000001u
#define NDIS_RECEIVE_FLAGS_DISPATCH_LEVEL                            0x00000001u
#define NDIS_RECEIVE_FLAGS_RESOURCES                                 0x00000002u
#define NDIS_RETURN_FLAGS_DISPATCH_LEVEL                             0x00000001u

#define NDIS_TEST_SEND_AT_DISPATCH_LEVEL(_f) \
    (((_f) & NDIS_SEND_FLAGS_DISPATCH_LEVEL) != 0u)
#define NDIS_TEST_RETURN_AT_DISPATCH_LEVEL(_f) \
    (((_f) & NDIS_RETURN_FLAGS_DISPATCH_LEVEL) != 0u)

/* NDIS 6.0 GeneralAttributes SupportedStatistics flags */
#define NDIS_STATISTICS_XMIT_OK_SUPPORTED                            0x00000001u
#define NDIS_STATISTICS_RCV_OK_SUPPORTED                             0x00000002u
#define NDIS_STATISTICS_XMIT_ERROR_SUPPORTED                         0x00000004u
#define NDIS_STATISTICS_RCV_ERROR_SUPPORTED                          0x00000008u
#define NDIS_STATISTICS_RCV_NO_BUFFER_SUPPORTED                      0x00000010u
#define NDIS_STATISTICS_DIRECTED_BYTES_XMIT_SUPPORTED                0x00000020u
#define NDIS_STATISTICS_DIRECTED_FRAMES_XMIT_SUPPORTED               0x00000040u
#define NDIS_STATISTICS_MULTICAST_BYTES_XMIT_SUPPORTED               0x00000080u
#define NDIS_STATISTICS_MULTICAST_FRAMES_XMIT_SUPPORTED              0x00000100u
#define NDIS_STATISTICS_BROADCAST_BYTES_XMIT_SUPPORTED               0x00000200u
#define NDIS_STATISTICS_BROADCAST_FRAMES_XMIT_SUPPORTED              0x00000400u
#define NDIS_STATISTICS_DIRECTED_BYTES_RCV_SUPPORTED                 0x00000800u
#define NDIS_STATISTICS_DIRECTED_FRAMES_RCV_SUPPORTED                0x00001000u
#define NDIS_STATISTICS_MULTICAST_BYTES_RCV_SUPPORTED                0x00002000u
#define NDIS_STATISTICS_MULTICAST_FRAMES_RCV_SUPPORTED               0x00004000u
#define NDIS_STATISTICS_BROADCAST_BYTES_RCV_SUPPORTED                0x00008000u
#define NDIS_STATISTICS_BROADCAST_FRAMES_RCV_SUPPORTED               0x00010000u
#define NDIS_STATISTICS_RCV_CRC_ERROR_SUPPORTED                      0x00020000u
#define NDIS_STATISTICS_TRANSMIT_QUEUE_LENGTH_SUPPORTED              0x00040000u

#define NDIS_OID_REQUEST_NDIS_RESERVED_SIZE                          16u

/* Interface types */
typedef enum _NDIS_INTERFACE_TYPE {
    NdisInterfaceInternal     = Internal,
    NdisInterfaceIsa          = Isa,
    NdisInterfaceEisa         = Eisa,
    NdisInterfaceMca          = MicroChannel,
    NdisInterfaceTurboChannel = TurboChannel,
    NdisInterfacePci          = PCIBus,
    NdisInterfacePcMcia       = PCMCIABus
} NDIS_INTERFACE_TYPE, *PNDIS_INTERFACE_TYPE;

typedef enum _NDIS_INTERRUPT_TYPE {
    NDIS_CONNECT_LINE_BASED    = 1,
    NDIS_CONNECT_MESSAGE_BASED = 2
} NDIS_INTERRUPT_TYPE, *PNDIS_INTERRUPT_TYPE;

typedef enum _NDIS_HALT_ACTION {
    NdisHaltDeviceDisabled = 0,
    NdisHaltDeviceInstanceDeInitialized,
    NdisHaltDevicePoweredDown,
    NdisHaltDeviceSurpriseRemoved,
    NdisHaltDeviceFailed,
    NdisHaltDeviceInitializationFailed,
    NdisHaltDeviceStopped
} NDIS_HALT_ACTION, *PNDIS_HALT_ACTION;

typedef enum _NDIS_SHUTDOWN_ACTION {
    NdisShutdownPowerOff = 0,
    NdisShutdownBugCheck
} NDIS_SHUTDOWN_ACTION, *PNDIS_SHUTDOWN_ACTION;

typedef enum _NDIS_DEVICE_PNP_EVENT {
    NdisDevicePnPEventQueryRemoved = 0,
    NdisDevicePnPEventRemoved,
    NdisDevicePnPEventSurpriseRemoved,
    NdisDevicePnPEventQueryStopped,
    NdisDevicePnPEventStopped,
    NdisDevicePnPEventPowerProfileChanged,
    NdisDevicePnPEventFilterListChanged,
    NdisDevicePnPEventMaximum
} NDIS_DEVICE_PNP_EVENT, *PNDIS_DEVICE_PNP_EVENT;

/* Spinlock */
typedef struct _NDIS_SPIN_LOCK {
    KSPIN_LOCK SpinLock;
    KIRQL      OldIrql;
} NDIS_SPIN_LOCK, *PNDIS_SPIN_LOCK;

/* PnP resource list passed in NDIS_MINIPORT_INIT_PARAMETERS */
typedef CM_PARTIAL_RESOURCE_LIST NDIS_RESOURCE_LIST, *PNDIS_RESOURCE_LIST;

/* Forward declarations */
typedef struct _NET_BUFFER              NET_BUFFER, *PNET_BUFFER;
typedef struct _NET_BUFFER_LIST         NET_BUFFER_LIST, *PNET_BUFFER_LIST;
typedef struct _NET_BUFFER_LIST_CONTEXT NET_BUFFER_LIST_CONTEXT, *PNET_BUFFER_LIST_CONTEXT;

/* Exact WDK AMD64 NET_BUFFER layout */
typedef union _NET_BUFFER_DATA_LENGTH {
    ULONG  DataLength;
    SIZE_T stDataLength;
} NET_BUFFER_DATA_LENGTH;

typedef struct _NET_BUFFER_DATA {
    PNET_BUFFER Next;
    PMDL        CurrentMdl;
    ULONG       CurrentMdlOffset;
    union {
        ULONG   DataLength;
        SIZE_T  stDataLength;
    };
    PMDL        MdlChain;
    ULONG       DataOffset;
} NET_BUFFER_DATA, *PNET_BUFFER_DATA;

typedef union _NET_BUFFER_HEADER {
    NET_BUFFER_DATA NetBufferData;
    SLIST_HEADER    Link;
} NET_BUFFER_HEADER, *PNET_BUFFER_HEADER;

struct _NET_BUFFER {
    union {
        struct {
            PNET_BUFFER Next;
            PMDL        CurrentMdl;
            ULONG       CurrentMdlOffset;
            union {
                ULONG   DataLength;
                SIZE_T  stDataLength;
            };
            PMDL        MdlChain;
            ULONG       DataOffset;
        };
        SLIST_HEADER      Link;
        NET_BUFFER_HEADER NetBufferHeader;
    };
    USHORT           ChecksumBias;
    USHORT           Reserved;
    NDIS_HANDLE      NdisPoolHandle;
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PVOID NdisReserved[2];
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PVOID ProtocolReserved[6];
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PVOID MiniportReserved[4];
    PHYSICAL_ADDRESS DataPhysicalAddress;
    PVOID            SharedMemoryOrSGList;
};

/* Exact WDK AMD64 NET_BUFFER_LIST layout */
typedef struct _NET_BUFFER_LIST_DATA {
    PNET_BUFFER_LIST Next;
    PNET_BUFFER      FirstNetBuffer;
} NET_BUFFER_LIST_DATA, *PNET_BUFFER_LIST_DATA;

typedef union _NET_BUFFER_LIST_HEADER {
    NET_BUFFER_LIST_DATA NetBufferListData;
    SLIST_HEADER         Link;
} NET_BUFFER_LIST_HEADER, *PNET_BUFFER_LIST_HEADER;

struct _NET_BUFFER_LIST {
    union {
        struct {
            PNET_BUFFER_LIST Next;
            PNET_BUFFER      FirstNetBuffer;
        };
        SLIST_HEADER           Link;
        NET_BUFFER_LIST_HEADER NetBufferListHeader;
    };
    PNET_BUFFER_LIST_CONTEXT Context;
    PNET_BUFFER_LIST         ParentNetBufferList;
    NDIS_HANDLE              NdisPoolHandle;
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PVOID NdisReserved[2];
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PVOID ProtocolReserved[4];
    DECLSPEC_ALIGN(MEMORY_ALLOCATION_ALIGNMENT) PVOID MiniportReserved[2];
    PVOID                    Scratch;
    NDIS_HANDLE              SourceHandle;
    ULONG                    NblFlags;
    LONG                     ChildRefCount;
    ULONG                    Flags;
    union {
        NDIS_STATUS          Status;
        ULONG                NdisReserved2;
    };
    PVOID                    NetBufferListInfo[1];
};

/* Official NDIS 6.0 NBL/NB accessor macros */
#define NET_BUFFER_NEXT_NB(_nb)            ((_nb)->Next)
#define NET_BUFFER_FIRST_MDL(_nb)          ((_nb)->MdlChain)
#define NET_BUFFER_DATA_LENGTH(_nb)        ((_nb)->DataLength)
#define NET_BUFFER_DATA_OFFSET(_nb)        ((_nb)->DataOffset)
#define NET_BUFFER_CURRENT_MDL(_nb)        ((_nb)->CurrentMdl)
#define NET_BUFFER_CURRENT_MDL_OFFSET(_nb) ((_nb)->CurrentMdlOffset)

#define NET_BUFFER_LIST_NEXT_NBL(_nbl)     ((_nbl)->Next)
#define NET_BUFFER_LIST_FIRST_NB(_nbl)     ((_nbl)->FirstNetBuffer)
#define NET_BUFFER_LIST_STATUS(_nbl)       ((_nbl)->Status)

typedef struct _NET_BUFFER_LIST_POOL_PARAMETERS {
    NDIS_OBJECT_HEADER Header;
    UCHAR              ProtocolId;
    BOOLEAN            fAllocateNetBuffer;
    USHORT             ContextSize;
    ULONG              PoolTag;
    ULONG              DataSize;
} NET_BUFFER_LIST_POOL_PARAMETERS, *PNET_BUFFER_LIST_POOL_PARAMETERS;

#define NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NET_BUFFER_LIST_POOL_PARAMETERS, DataSize)

/* NDIS 6.0 OID Request */
typedef struct _NDIS_OID_REQUEST {
    NDIS_OBJECT_HEADER Header;
    NDIS_REQUEST_TYPE  RequestType;
    NDIS_PORT_NUMBER   PortNumber;
    UINT               Timeout;
    PVOID              RequestId;
    NDIS_HANDLE        RequestHandle;
    union {
        NDIS_OID Oid;
        struct {
            NDIS_OID Oid;
            PVOID    InformationBuffer;
            UINT     InformationBufferLength;
            UINT     BytesWritten;
            UINT     BytesNeeded;
        } QUERY_INFORMATION;
        struct {
            NDIS_OID Oid;
            PVOID    InformationBuffer;
            UINT     InformationBufferLength;
            UINT     BytesRead;
            UINT     BytesNeeded;
        } SET_INFORMATION;
        struct {
            NDIS_OID Oid;
            PVOID    InformationBuffer;
            ULONG    InputBufferLength;
            ULONG    OutputBufferLength;
            ULONG    MethodId;
            UINT     BytesWritten;
            UINT     BytesRead;
            UINT     BytesNeeded;
        } METHOD_INFORMATION;
    } DATA;
    UCHAR  NdisReserved[NDIS_OID_REQUEST_NDIS_RESERVED_SIZE * sizeof(PVOID)];
    UCHAR  MiniportReserved[2 * sizeof(PVOID)];
    UCHAR  SourceReserved[2 * sizeof(PVOID)];
    UCHAR  SupportedRevision;
    UCHAR  Reserved1;
    USHORT Reserved2;
} NDIS_OID_REQUEST, *PNDIS_OID_REQUEST;

#define NDIS_SIZEOF_OID_REQUEST_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_OID_REQUEST, Reserved2)

/* NDIS 6.0 Status Indication */
typedef struct _NDIS_STATUS_INDICATION {
    NDIS_OBJECT_HEADER Header;
    NDIS_HANDLE        SourceHandle;
    NDIS_PORT_NUMBER   PortNumber;
    NDIS_STATUS        StatusCode;
    ULONG              Flags;
    NDIS_HANDLE        DestinationHandle;
    PVOID              RequestId;
    PVOID              StatusBuffer;
    ULONG              StatusBufferSize;
    GUID               Guid;
    PVOID              NdisReserved[4];
} NDIS_STATUS_INDICATION, *PNDIS_STATUS_INDICATION;

#define NDIS_SIZEOF_STATUS_INDICATION_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_STATUS_INDICATION, NdisReserved)

/* NDIS 6.0 Configuration Object */
typedef struct _NDIS_CONFIGURATION_OBJECT {
    NDIS_OBJECT_HEADER Header;
    NDIS_HANDLE        NdisHandle;
    ULONG              Flags;
} NDIS_CONFIGURATION_OBJECT, *PNDIS_CONFIGURATION_OBJECT;

#define NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_CONFIGURATION_OBJECT, Flags)

/* NDIS 6.0 PnP / Pause / Restart / Init parameters */
typedef struct _NET_DEVICE_PNP_EVENT {
    NDIS_OBJECT_HEADER    Header;
    NDIS_PORT_NUMBER      PortNumber;
    NDIS_DEVICE_PNP_EVENT DevicePnPEvent;
    PVOID                 InformationBuffer;
    ULONG                 InformationBufferLength;
    UCHAR                 NdisReserved[2 * sizeof(PVOID)];
} NET_DEVICE_PNP_EVENT, *PNET_DEVICE_PNP_EVENT;

typedef struct _NDIS_MINIPORT_PAUSE_PARAMETERS {
    NDIS_OBJECT_HEADER Header;
    ULONG              Flags;
    ULONG              PauseReason;
} NDIS_MINIPORT_PAUSE_PARAMETERS, *PNDIS_MINIPORT_PAUSE_PARAMETERS;

typedef struct _NDIS_RESTART_ATTRIBUTES NDIS_RESTART_ATTRIBUTES, *PNDIS_RESTART_ATTRIBUTES;

typedef struct _NDIS_MINIPORT_RESTART_PARAMETERS {
    NDIS_OBJECT_HEADER       Header;
    PNDIS_RESTART_ATTRIBUTES RestartAttributes;
    ULONG                    Flags;
} NDIS_MINIPORT_RESTART_PARAMETERS, *PNDIS_MINIPORT_RESTART_PARAMETERS;

typedef struct _NDIS_MINIPORT_INIT_PARAMETERS {
    NDIS_OBJECT_HEADER                   Header;
    ULONG                                Flags;
    PNDIS_RESOURCE_LIST                  AllocatedResources;
    NDIS_HANDLE                          IMDeviceInstanceContext;
    NDIS_HANDLE                          MiniportAddDeviceContext;
    NET_IFINDEX                          IfIndex;
    NET_LUID                             NetLuid;
    PNDIS_PORT_AUTHENTICATION_PARAMETERS DefaultPortAuthStates;
    PNDIS_PCI_DEVICE_CUSTOM_PROPERTIES   PciDeviceCustomProperties;
} NDIS_MINIPORT_INIT_PARAMETERS, *PNDIS_MINIPORT_INIT_PARAMETERS;

/* NDIS 6.0 Miniport Adapter Attributes */
typedef struct _NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES {
    NDIS_OBJECT_HEADER  Header;
    NDIS_HANDLE         MiniportAdapterContext;
    ULONG               AttributeFlags;
    UINT                CheckForHangTimeInSeconds;
    NDIS_INTERFACE_TYPE InterfaceType;
} NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES, *PNDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES;

#define NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES, InterfaceType)

typedef struct _NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES {
    NDIS_OBJECT_HEADER               Header;
    ULONG                            Flags;
    NDIS_MEDIUM                      MediaType;
    NDIS_PHYSICAL_MEDIUM             PhysicalMediumType;
    ULONG                            MtuSize;
    ULONG64                          MaxXmitLinkSpeed;
    ULONG64                          XmitLinkSpeed;
    ULONG64                          MaxRcvLinkSpeed;
    ULONG64                          RcvLinkSpeed;
    NDIS_MEDIA_CONNECT_STATE         MediaConnectState;
    NDIS_MEDIA_DUPLEX_STATE          MediaDuplexState;
    ULONG                            LookaheadSize;
    PNDIS_PNP_CAPABILITIES           PowerManagementCapabilities;
    ULONG                            MacOptions;
    ULONG                            SupportedPacketFilters;
    ULONG                            MaxMulticastListSize;
    USHORT                           MacAddressLength;
    UCHAR                            PermanentMacAddress[NDIS_MAX_PHYS_ADDRESS_LENGTH];
    UCHAR                            CurrentMacAddress[NDIS_MAX_PHYS_ADDRESS_LENGTH];
    PNDIS_RECEIVE_SCALE_CAPABILITIES RecvScaleCapabilities;
    NET_IF_ACCESS_TYPE               AccessType;
    NET_IF_DIRECTION_TYPE            DirectionType;
    NET_IF_CONNECTION_TYPE           ConnectionType;
    NET_IFTYPE                       IfType;
    BOOLEAN                          IfConnectorPresent;
    ULONG                            SupportedStatistics;
    ULONG                            SupportedPauseFunctions;
    ULONG                            DataBackFillSize;
    ULONG                            ContextBackFillSize;
    PNDIS_OID                        SupportedOidList;
    ULONG                            SupportedOidListLength;
    ULONG                            AutoNegotiationFlags;
} NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, *PNDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES;

#define NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, AutoNegotiationFlags)

typedef union _NDIS_MINIPORT_ADAPTER_ATTRIBUTES {
    NDIS_OBJECT_HEADER                            Header;
    NDIS_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES RegistrationAttributes;
    NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES      GeneralAttributes;
} NDIS_MINIPORT_ADAPTER_ATTRIBUTES, *PNDIS_MINIPORT_ADAPTER_ATTRIBUTES;

/* NDIS 6.0 Miniport Callback Function Pointer Types */
typedef NDIS_STATUS (NTAPI *SET_OPTIONS_HANDLER)(
    IN NDIS_HANDLE NdisDriverHandle,
    IN NDIS_HANDLE DriverContext);
typedef NDIS_STATUS (NTAPI *MINIPORT_INITIALIZE_HANDLER)(
    IN NDIS_HANDLE NdisMiniportHandle,
    IN NDIS_HANDLE MiniportDriverContext,
    IN PNDIS_MINIPORT_INIT_PARAMETERS MiniportInitParameters);
typedef VOID (NTAPI *MINIPORT_HALT_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN NDIS_HALT_ACTION HaltAction);
typedef VOID (NTAPI *MINIPORT_DRIVER_UNLOAD)(
    IN PDRIVER_OBJECT DriverObject);
typedef NDIS_STATUS (NTAPI *MINIPORT_PAUSE_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNDIS_MINIPORT_PAUSE_PARAMETERS MiniportPauseParameters);
typedef NDIS_STATUS (NTAPI *MINIPORT_RESTART_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNDIS_MINIPORT_RESTART_PARAMETERS MiniportRestartParameters);
typedef NDIS_STATUS (NTAPI *MINIPORT_OID_REQUEST_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNDIS_OID_REQUEST OidRequest);
typedef VOID (NTAPI *MINIPORT_SEND_NET_BUFFER_LISTS_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNET_BUFFER_LIST NetBufferLists,
    IN NDIS_PORT_NUMBER PortNumber,
    IN ULONG SendFlags);
typedef VOID (NTAPI *MINIPORT_RETURN_NET_BUFFER_LISTS_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNET_BUFFER_LIST NetBufferLists,
    IN ULONG ReturnFlags);
typedef VOID (NTAPI *MINIPORT_CANCEL_SEND_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PVOID CancelId);
typedef BOOLEAN (NTAPI *MINIPORT_CHECK_FOR_HANG_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext);
typedef NDIS_STATUS (NTAPI *MINIPORT_RESET_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    OUT PBOOLEAN AddressingReset);
typedef VOID (NTAPI *MINIPORT_DEVICE_PNP_EVENT_NOTIFY_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PNET_DEVICE_PNP_EVENT NetDevicePnPEvent);
typedef VOID (NTAPI *MINIPORT_SHUTDOWN_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN NDIS_SHUTDOWN_ACTION ShutdownAction);
typedef VOID (NTAPI *MINIPORT_CANCEL_OID_REQUEST_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PVOID RequestId);

/* NDIS 6.0 Miniport Driver Characteristics (Revision 1) */
typedef struct _NDIS_MINIPORT_DRIVER_CHARACTERISTICS {
    NDIS_OBJECT_HEADER                       Header;
    UCHAR                                    MajorNdisVersion;
    UCHAR                                    MinorNdisVersion;
    UCHAR                                    MajorDriverVersion;
    UCHAR                                    MinorDriverVersion;
    ULONG                                    Flags;
    SET_OPTIONS_HANDLER                      SetOptionsHandler;
    MINIPORT_INITIALIZE_HANDLER              InitializeHandlerEx;
    MINIPORT_HALT_HANDLER                    HaltHandlerEx;
    MINIPORT_DRIVER_UNLOAD                   UnloadHandler;
    MINIPORT_PAUSE_HANDLER                   PauseHandler;
    MINIPORT_RESTART_HANDLER                 RestartHandler;
    MINIPORT_OID_REQUEST_HANDLER             OidRequestHandler;
    MINIPORT_SEND_NET_BUFFER_LISTS_HANDLER   SendNetBufferListsHandler;
    MINIPORT_RETURN_NET_BUFFER_LISTS_HANDLER ReturnNetBufferListsHandler;
    MINIPORT_CANCEL_SEND_HANDLER             CancelSendHandler;
    MINIPORT_CHECK_FOR_HANG_HANDLER          CheckForHangHandlerEx;
    MINIPORT_RESET_HANDLER                   ResetHandlerEx;
    MINIPORT_DEVICE_PNP_EVENT_NOTIFY_HANDLER DevicePnPEventNotifyHandler;
    MINIPORT_SHUTDOWN_HANDLER                ShutdownHandlerEx;
    MINIPORT_CANCEL_OID_REQUEST_HANDLER      CancelOidRequestHandler;
} NDIS_MINIPORT_DRIVER_CHARACTERISTICS, *PNDIS_MINIPORT_DRIVER_CHARACTERISTICS;

#define NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_MINIPORT_DRIVER_CHARACTERISTICS, CancelOidRequestHandler)

/* NDIS 6.0 Interrupt Characteristics (Revision 1) */
typedef BOOLEAN (NTAPI *MINIPORT_ISR_HANDLER)(
    IN NDIS_HANDLE MiniportInterruptContext,
    OUT PBOOLEAN QueueDefaultInterruptDpc,
    OUT PULONG TargetProcessors);
typedef VOID (NTAPI *MINIPORT_INTERRUPT_DPC_HANDLER)(
    IN NDIS_HANDLE MiniportInterruptContext,
    IN PVOID MiniportDpcContext,
    IN PVOID ReceiveThrottleParameters,
    IN PVOID NdisReserved2);
typedef VOID (NTAPI *MINIPORT_DISABLE_INTERRUPT_HANDLER)(
    IN NDIS_HANDLE MiniportInterruptContext);
typedef VOID (NTAPI *MINIPORT_ENABLE_INTERRUPT_HANDLER)(
    IN NDIS_HANDLE MiniportInterruptContext);
typedef BOOLEAN (NTAPI *MINIPORT_SYNCHRONIZE_INTERRUPT_HANDLER)(
    IN PVOID SynchronizeContext);

typedef struct _NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS {
    NDIS_OBJECT_HEADER                  Header;
    MINIPORT_ISR_HANDLER                InterruptHandler;
    MINIPORT_INTERRUPT_DPC_HANDLER      InterruptDpcHandler;
    MINIPORT_DISABLE_INTERRUPT_HANDLER  DisableInterruptHandler;
    MINIPORT_ENABLE_INTERRUPT_HANDLER   EnableInterruptHandler;
    BOOLEAN                             MsiSupported;
    BOOLEAN                             MsiSyncWithAllMessages;
    PVOID                               MessageInterruptHandler;
    PVOID                               MessageInterruptDpcHandler;
    PVOID                               DisableMessageInterruptHandler;
    PVOID                               EnableMessageInterruptHandler;
    NDIS_INTERRUPT_TYPE                 InterruptType;
    PVOID                               MessageInfoTable;
} NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS, *PNDIS_MINIPORT_INTERRUPT_CHARACTERISTICS;

#define NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_MINIPORT_INTERRUPT_CHARACTERISTICS, MessageInfoTable)

/* NDIS 6.0 Scatter/Gather DMA Description (Revision 1) */
typedef VOID (NTAPI *MINIPORT_PROCESS_SG_LIST_HANDLER)(
    IN PDEVICE_OBJECT DeviceObject,
    IN PVOID Reserved,
    IN PSCATTER_GATHER_LIST ScatterGatherListBuffer,
    IN PVOID Context);
typedef VOID (NTAPI *MINIPORT_ALLOCATE_SHARED_MEM_COMPLETE_HANDLER)(
    IN NDIS_HANDLE MiniportAdapterContext,
    IN PVOID VirtualAddress,
    IN PNDIS_PHYSICAL_ADDRESS PhysicalAddress,
    IN ULONG Length,
    IN PVOID Context);

typedef struct _NDIS_SG_DMA_DESCRIPTION {
    NDIS_OBJECT_HEADER                            Header;
    ULONG                                         Flags;
    ULONG                                         MaximumPhysicalMapping;
    MINIPORT_PROCESS_SG_LIST_HANDLER              ProcessSGListHandler;
    MINIPORT_ALLOCATE_SHARED_MEM_COMPLETE_HANDLER SharedMemAllocateCompleteHandler;
    ULONG                                         ScatterGatherListSize;
} NDIS_SG_DMA_DESCRIPTION, *PNDIS_SG_DMA_DESCRIPTION;

#define NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1 \
    RTL_SIZEOF_THROUGH_FIELD(NDIS_SG_DMA_DESCRIPTION, ScatterGatherListSize)

/* Compile-time WDK AMD64 ABI layout assertions */
_Static_assert(sizeof(CM_PARTIAL_RESOURCE_DESCRIPTOR) == 20u, "CM_PARTIAL_RESOURCE_DESCRIPTOR size");
_Static_assert(__builtin_offsetof(CM_PARTIAL_RESOURCE_LIST, PartialDescriptors) == 8u, "CM_PARTIAL_RESOURCE_LIST offset");
_Static_assert(sizeof(MDL) == 48u, "MDL AMD64 size");
_Static_assert(__builtin_offsetof(MDL, ByteCount) == 40u, "MDL.ByteCount AMD64 offset");
_Static_assert(sizeof(NDIS_SPIN_LOCK) == 16u, "NDIS_SPIN_LOCK AMD64 size");
_Static_assert(NDIS_SIZEOF_MINIPORT_DRIVER_CHARACTERISTICS_REVISION_1 == 136u, "DriverChars Rev1 size");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_DRIVER_CHARACTERISTICS, InitializeHandlerEx) == 0x18u, "InitEx offset");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_DRIVER_CHARACTERISTICS, CancelOidRequestHandler) == 0x80u, "CancelOid offset");
_Static_assert(NDIS_SIZEOF_MINIPORT_ADAPTER_REGISTRATION_ATTRIBUTES_REVISION_1 == 28u, "RegAttrs Rev1 size");
_Static_assert(NDIS_SIZEOF_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES_REVISION_1 == 216u, "GenAttrs Rev1 size");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, MediaType) == 0x08u, "GenAttrs.MediaType");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, MaxXmitLinkSpeed) == 0x18u, "GenAttrs.MaxXmitLinkSpeed");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, PermanentMacAddress) == 0x5Eu, "GenAttrs.PermanentMacAddress");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, IfType) == 0xB4u, "GenAttrs.IfType");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, SupportedStatistics) == 0xB8u, "GenAttrs.SupportedStatistics");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, SupportedOidList) == 0xC8u, "GenAttrs.SupportedOidList");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_ADAPTER_GENERAL_ATTRIBUTES, AutoNegotiationFlags) == 0xD4u, "GenAttrs.AutoNegotiationFlags");
_Static_assert(NDIS_SIZEOF_MINIPORT_INTERRUPT_CHARACTERISTICS_REVISION_1 == 96u, "IntrChars Rev1 size");
_Static_assert(NDIS_SIZEOF_SG_DMA_DESCRIPTION_REVISION_1 == 36u, "SgDma Rev1 size");
_Static_assert(NDIS_SIZEOF_NET_BUFFER_LIST_POOL_PARAMETERS_REVISION_1 == 16u, "NblPoolParams Rev1 size");
_Static_assert(NDIS_SIZEOF_STATUS_INDICATION_REVISION_1 == 112u, "StatusIndication Rev1 size");
_Static_assert(NDIS_SIZEOF_CONFIGURATION_OBJECT_REVISION_1 == 20u, "ConfigObj Rev1 size");
_Static_assert(__builtin_offsetof(NET_BUFFER, CurrentMdl) == 0x08u, "NB.CurrentMdl");
_Static_assert(__builtin_offsetof(NET_BUFFER, DataLength) == 0x18u, "NB.DataLength");
_Static_assert(__builtin_offsetof(NET_BUFFER, MdlChain) == 0x20u, "NB.MdlChain");
_Static_assert(__builtin_offsetof(NET_BUFFER, DataOffset) == 0x28u, "NB.DataOffset");
_Static_assert(__builtin_offsetof(NET_BUFFER_LIST, FirstNetBuffer) == 0x08u, "NBL.FirstNetBuffer");
_Static_assert(__builtin_offsetof(NET_BUFFER_LIST, NdisPoolHandle) == 0x20u, "NBL.NdisPoolHandle");
_Static_assert(__builtin_offsetof(NET_BUFFER_LIST, NdisReserved) == 0x30u, "NBL.NdisReserved");
_Static_assert(__builtin_offsetof(NET_BUFFER_LIST, MiniportReserved) == 0x60u, "NBL.MiniportReserved");
_Static_assert(__builtin_offsetof(NET_BUFFER_LIST, SourceHandle) == 0x78u, "NBL.SourceHandle");
_Static_assert(__builtin_offsetof(NET_BUFFER_LIST, Status) == 0x8Cu, "NBL.Status");
_Static_assert(__builtin_offsetof(NDIS_OID_REQUEST, DATA) == 0x20u, "OidReq.DATA");
_Static_assert(__builtin_offsetof(NDIS_OID_REQUEST, DATA.QUERY_INFORMATION.InformationBuffer) == 0x28u, "OidReq.InfoBuf");
_Static_assert(__builtin_offsetof(NDIS_MINIPORT_INIT_PARAMETERS, AllocatedResources) == 0x08u, "InitParams.AllocatedResources");

/* Direct NT 6.0 - 6.3 (Vista RTM baseline) NDIS.SYS function imports */
NDISAPI NDIS_STATUS NTAPI NdisMRegisterMiniportDriver(
    IN PDRIVER_OBJECT DriverObject,
    IN PUNICODE_STRING RegistryPath,
    IN NDIS_HANDLE MiniportDriverContext OPTIONAL,
    IN PNDIS_MINIPORT_DRIVER_CHARACTERISTICS MiniportDriverCharacteristics,
    OUT PNDIS_HANDLE NdisMiniportDriverHandle);

NDISAPI VOID NTAPI NdisMDeregisterMiniportDriver(
    IN NDIS_HANDLE NdisMiniportDriverHandle);

NDISAPI NDIS_STATUS NTAPI NdisMSetMiniportAttributes(
    IN NDIS_HANDLE NdisMiniportHandle,
    IN PNDIS_MINIPORT_ADAPTER_ATTRIBUTES MiniportAttributes);

NDISAPI ULONG NTAPI NdisMGetBusData(
    IN NDIS_HANDLE NdisMiniportHandle,
    IN ULONG WhichSpace,
    IN ULONG Offset,
    OUT PVOID Buffer,
    IN ULONG Length);

NDISAPI NDIS_STATUS NTAPI NdisMRegisterIoPortRange(
    OUT PVOID *PortOffset,
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN UINT InitialPort,
    IN UINT NumberOfPorts);

NDISAPI VOID NTAPI NdisMDeregisterIoPortRange(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN UINT InitialPort,
    IN UINT NumberOfPorts,
    IN PVOID PortOffset);

NDISAPI NDIS_STATUS NTAPI NdisMMapIoSpace(
    OUT PVOID *VirtualAddress,
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN NDIS_PHYSICAL_ADDRESS PhysicalAddress,
    IN UINT Length);

NDISAPI VOID NTAPI NdisMUnmapIoSpace(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN PVOID VirtualAddress,
    IN UINT Length);

NDISAPI NDIS_STATUS NTAPI NdisMRegisterScatterGatherDma(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN OUT PNDIS_SG_DMA_DESCRIPTION DmaDescription,
    OUT PNDIS_HANDLE NdisMiniportDmaHandle);

NDISAPI VOID NTAPI NdisMDeregisterScatterGatherDma(
    IN NDIS_HANDLE NdisMiniportDmaHandle);

NDISAPI VOID NTAPI NdisMAllocateSharedMemory(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN ULONG Length,
    IN BOOLEAN Cached,
    OUT PVOID *VirtualAddress,
    OUT PNDIS_PHYSICAL_ADDRESS PhysicalAddress);

NDISAPI VOID NTAPI NdisMFreeSharedMemory(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN ULONG Length,
    IN BOOLEAN Cached,
    IN PVOID VirtualAddress,
    IN NDIS_PHYSICAL_ADDRESS PhysicalAddress);

NDISAPI NDIS_STATUS NTAPI NdisMRegisterInterruptEx(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN NDIS_HANDLE MiniportInterruptContext,
    IN PNDIS_MINIPORT_INTERRUPT_CHARACTERISTICS MiniportInterruptCharacteristics,
    OUT PNDIS_HANDLE NdisInterruptHandle);

NDISAPI VOID NTAPI NdisMDeregisterInterruptEx(
    IN NDIS_HANDLE NdisInterruptHandle);

NDISAPI BOOLEAN NTAPI NdisMSynchronizeWithInterruptEx(
    IN NDIS_HANDLE NdisInterruptHandle,
    IN ULONG MessageId,
    IN MINIPORT_SYNCHRONIZE_INTERRUPT_HANDLER SynchronizeFunction,
    IN PVOID SynchronizeContext);

NDISAPI PVOID NTAPI NdisAllocateMemoryWithTagPriority(
    IN NDIS_HANDLE NdisHandle,
    IN UINT Length,
    IN ULONG Tag,
    IN EX_POOL_PRIORITY Priority);

NDISAPI VOID NTAPI NdisFreeMemory(
    IN PVOID VirtualAddress,
    IN UINT Length,
    IN UINT MemoryFlags);

NDISAPI NDIS_HANDLE NTAPI NdisAllocateNetBufferListPool(
    IN NDIS_HANDLE NdisHandle OPTIONAL,
    IN PNET_BUFFER_LIST_POOL_PARAMETERS Parameters);

NDISAPI VOID NTAPI NdisFreeNetBufferListPool(
    IN NDIS_HANDLE PoolHandle);

NDISAPI PNET_BUFFER_LIST NTAPI NdisAllocateNetBufferAndNetBufferList(
    IN NDIS_HANDLE PoolHandle,
    IN USHORT ContextSize,
    IN USHORT ContextBackFill,
    IN PMDL MdlChain OPTIONAL,
    IN ULONG DataOffset,
    IN SIZE_T DataLength);

NDISAPI VOID NTAPI NdisFreeNetBufferList(
    IN PNET_BUFFER_LIST NetBufferList);

NDISAPI PMDL NTAPI NdisAllocateMdl(
    IN NDIS_HANDLE NdisHandle,
    IN PVOID VirtualAddress,
    IN UINT Length);

NDISAPI VOID NTAPI NdisFreeMdl(
    IN PMDL Mdl);

NDISAPI PVOID NTAPI NdisGetDataBuffer(
    IN PNET_BUFFER NetBuffer,
    IN ULONG BytesNeeded,
    IN PVOID Storage OPTIONAL,
    IN UINT AlignMultiple,
    IN UINT AlignOffset);

NDISAPI VOID NTAPI NdisMIndicateReceiveNetBufferLists(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN PNET_BUFFER_LIST NetBufferLists,
    IN NDIS_PORT_NUMBER PortNumber,
    IN ULONG NumberOfNetBufferLists,
    IN ULONG ReceiveFlags);

NDISAPI VOID NTAPI NdisMSendNetBufferListsComplete(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN PNET_BUFFER_LIST NetBufferLists,
    IN ULONG SendCompleteFlags);

NDISAPI VOID NTAPI NdisMIndicateStatusEx(
    IN NDIS_HANDLE MiniportAdapterHandle,
    IN PNDIS_STATUS_INDICATION StatusIndication);

NDISAPI VOID NTAPI NdisMPauseComplete(
    IN NDIS_HANDLE MiniportAdapterHandle);

NDISAPI NDIS_STATUS NTAPI NdisOpenConfigurationEx(
    IN PNDIS_CONFIGURATION_OBJECT ConfigObject,
    OUT PNDIS_HANDLE ConfigurationHandle);

NDISAPI VOID NTAPI NdisCloseConfiguration(
    IN NDIS_HANDLE ConfigurationHandle);

NDISAPI VOID NTAPI NdisReadNetworkAddress(
    OUT PNDIS_STATUS Status,
    OUT PVOID *NetworkAddress,
    OUT PUINT NetworkAddressLength,
    IN NDIS_HANDLE ConfigurationHandle);

NDISAPI VOID NTAPI NdisAllocateSpinLock(IN PNDIS_SPIN_LOCK SpinLock);
NDISAPI VOID NTAPI NdisFreeSpinLock(IN PNDIS_SPIN_LOCK SpinLock);
NDISAPI VOID NTAPI NdisAcquireSpinLock(IN PNDIS_SPIN_LOCK SpinLock);
NDISAPI VOID NTAPI NdisReleaseSpinLock(IN PNDIS_SPIN_LOCK SpinLock);
NDISAPI VOID NTAPI NdisDprAcquireSpinLock(IN PNDIS_SPIN_LOCK SpinLock);
NDISAPI VOID NTAPI NdisDprReleaseSpinLock(IN PNDIS_SPIN_LOCK SpinLock);

#endif /* G7NET_USE_WDK */

#endif /* GLASS7_NDIS6_ABI_H */
