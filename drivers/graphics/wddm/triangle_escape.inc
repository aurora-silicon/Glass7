/* SPDX-License-Identifier: MIT
 * Synchronous lab escape on the private RAM profile. The firmware owns the
 * output. A pending/failed transaction is never reset by a new requester. */
#include "triangle.h"

static NTSTATUS G7Escape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ESCAPE e) {
    static volatile LONG owner;
    ADAPTER *a = hAdapter;
    if (!e || !e->pPrivateDriverData || e->PrivateDriverDataSize != sizeof(G7_TRIANGLE) ||
        !e->Flags.HardwareAccess || !a || !a->irq || !a->regs ||
        KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_NOT_SUPPORTED;
    G7_TRIANGLE *t = e->pPrivateDriverData;
    if (t->magic != G7_TRI_ID || t->sequence || (t->color >> 24) != 255u)
        return STATUS_INVALID_PARAMETER;
    for (UINT i = 0; i < 3; i++)
        if (!G7_TRI_XY_OK(t->xy[i])) return STATUS_INVALID_PARAMETER;
    if (InterlockedCompareExchange(&owner, 1, 0)) return STATUS_DEVICE_BUSY;
    NTSTATUS result = STATUS_NOT_SUPPORTED;
#define TRI_REG(off) ((volatile ULONG *)((PUCHAR)a->regs + (off)))
    if (READ_REGISTER_ULONG(TRI_REG(G7_TRI_BASE)) == G7_TRI_ID) {
        ULONG state = READ_REGISTER_ULONG(TRI_REG(G7_TRI_STATUS));
        ULONG prev = READ_REGISTER_ULONG(TRI_REG(G7_TRI_DONE));
        if ((state == G7_TRI_IDLE || state == G7_TRI_READY) && prev < G7_TRI_MAX_DRAWS) {
            WRITE_REGISTER_ULONG(TRI_REG(G7_TRI_COLOR), t->color);
            for (UINT i = 0; i < 3; i++)
                WRITE_REGISTER_ULONG(TRI_REG(G7_TRI_XY + i * 4u), t->xy[i]);
            WRITE_REGISTER_ULONG(TRI_REG(G7_TRI_REQUEST), prev + 1u);
            result = STATUS_IO_TIMEOUT;
            ULONGLONG deadline = KeQueryInterruptTime() + 10000000ULL;
            LARGE_INTEGER wait;
            wait.QuadPart = -10000; /* 1 ms, no lock held on the host */
            for (UINT tries = 0; tries < 1000u; tries++) {
                state = READ_REGISTER_ULONG(TRI_REG(G7_TRI_STATUS));
                if (state == G7_TRI_READY && READ_REGISTER_ULONG(TRI_REG(G7_TRI_DONE)) == prev + 1u) {
                    for (UINT i = 0; i < G7_TRI_WORDS; i++)
                        t->mask[i] = READ_REGISTER_ULONG(TRI_REG(G7_TRI_READBACK + i * 4u));
                    if (READ_REGISTER_ULONG(TRI_REG(G7_TRI_STATUS)) == G7_TRI_READY &&
                        READ_REGISTER_ULONG(TRI_REG(G7_TRI_DONE)) == prev + 1u) {
                        t->sequence = prev + 1u;
                        result = STATUS_SUCCESS;
                    }
                    break;
                }
                if (state == G7_TRI_FAULT || KeQueryInterruptTime() >= deadline) break;
                KeDelayExecutionThread(KernelMode, FALSE, &wait);
            }
        }
    }
#undef TRI_REG
    InterlockedExchange(&owner, 0);
    return result;
}
