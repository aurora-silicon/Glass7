// SPDX-License-Identifier: MIT
// The host lab inherits a private nonblocking socket in place of the USB
// controller. Keep the firmware queues, pump, UART interrupts and serial.sys.
#include <sys/socket.h>
#include <stdint.h>
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef struct { UINT64 Arg0, Arg1, Arg2, Arg3; } ARM_HVC_ARGS;
#define STATIC static
#define VOID void
#define ZeroMem(p,n) memset((p), 0, (n))
#define AURORA_CSM_CTL_MAGIC 1
#define AURORA_CSM_CTL_ACK 2

extern void g7_metal_frame(const uint32_t *, uint32_t, uint32_t, uint32_t);
extern void g7_metal_report(void);

static void ArmCallHvc(ARM_HVC_ARGS *args)
{
    static int fd = -1;
    if (fd < 0) {
        const char *number = getenv("G7_LAB_FD");
        if (!number || (fd = atoi(number)) < 3)
            exit(72);
    }
    if (args->Arg0 != AURORA_CSM_CTL_MAGIC || args->Arg1 != 0x47374331 ||
        (args->Arg2 & 255) > 8)
        exit(73);
    size_t bytes = args->Arg2 & 255;
    ssize_t n = bytes ? send(fd, &args->Arg3, bytes, MSG_DONTWAIT) : 0;
    args->Arg0 = AURORA_CSM_CTL_ACK;
    args->Arg1 = n > 0 ? n : 0;
    args->Arg3 = 0;
    n = args->Arg2 & 0x100 ? recv(fd, &args->Arg3, 8, MSG_DONTWAIT) : 0;
    args->Arg2 = n > 0 ? n : 0;
}

#include "Glass7Console.inc"
