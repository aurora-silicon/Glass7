/* SPDX-License-Identifier: MIT
 * RAM-only V3. Post returns after the doorbell is accepted. Collect is
 * a separate escape, with the caller's fence and process checked before
 * reading or releasing a slot. Never hold the MMIO lock during a wait. */
#include "triangle.h"

#define TRI_REG(off) ((volatile ULONG *)((PUCHAR)a->regs + (off)))
#define TRI_READ(off) READ_REGISTER_ULONG(TRI_REG(off))
#define TRI_WRITE(off,v) WRITE_REGISTER_ULONG(TRI_REG(off),(v))

static NTSTATUS G7Escape(IN_CONST_HANDLE hAdapter, IN_CONST_PDXGKARG_ESCAPE e) {
    ADAPTER *a = hAdapter;
    if (!e || !e->pPrivateDriverData || !a || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_NOT_SUPPORTED;
    if (e->PrivateDriverDataSize == sizeof(G7_3D_SYNC_ESCAPE))
        return g7_3d_escape(a, e);
    if (e->PrivateDriverDataSize == sizeof(G7_2D_SYNC_ESCAPE)) {
        G7_2D_SYNC_ESCAPE esc;
        RtlCopyMemory(&esc, e->pPrivateDriverData, sizeof(esc));
        if (esc.magic != G7_2D_SYNC_MAGIC || esc.reserved != 0u)
            return STATUS_INVALID_PARAMETER;
        UINT32 err = G7_2D_OK;
        switch (esc.op) {
        case G7_2D_ESC_QUERY_CAPS:
            break;
        case G7_2D_ESC_SYNC_READ:
            if (a->accel2d) {
                if (esc.hAllocation == 0u) {
                    err = g7_2d_sync_read(a, 0u);
                } else {
                    DXGKARGCB_GETHANDLEDATA get = {0};
                    get.hObject = esc.hAllocation;
                    get.Type = DXGK_HANDLE_ALLOCATION;
                    const G7_ALLOC *al = (const G7_ALLOC *)a->k.DxgkCbGetHandleData(&get);
                    if (!al || al->magic != G7_ALLOC_MAGIC)
                        return STATUS_INVALID_HANDLE;
                    err = g7_2d_sync_read(a, al->surf_id);
                }
            }
            break;
        case G7_2D_ESC_MARK_CPU_DIRTY:
            if (a->accel2d) {
                if (esc.hAllocation == 0u)
                    return STATUS_INVALID_PARAMETER;
                DXGKARGCB_GETHANDLEDATA get = {0};
                get.hObject = esc.hAllocation;
                get.Type = DXGK_HANDLE_ALLOCATION;
                const G7_ALLOC *al = (const G7_ALLOC *)a->k.DxgkCbGetHandleData(&get);
                if (!al || al->magic != G7_ALLOC_MAGIC)
                    return STATUS_INVALID_HANDLE;
                err = g7_2d_mark_cpu_dirty(a, al->surf_id);
            }
            break;
        default:
            return STATUS_INVALID_PARAMETER;
        }
        esc.caps_out = a->accel2d ? a->accel2d_caps : 0u;
        esc.status_out = err;
        RtlCopyMemory(e->pPrivateDriverData, &esc, sizeof(esc));
        return STATUS_SUCCESS;
    }
    if (!e->Flags.HardwareAccess || !a->irq || !a->regs)
        return STATUS_NOT_SUPPORTED;
    BOOLEAN submit = e->PrivateDriverDataSize == sizeof(G7_TRI_COMMAND);
    if (!submit && e->PrivateDriverDataSize != sizeof(G7_TRIANGLE))
        return STATUS_INVALID_PARAMETER;
    G7_TRI_COMMAND cmd = *(const G7_TRI_COMMAND *)e->pPrivateDriverData;
    if (cmd.magic != G7_TRI_ID) return STATUS_INVALID_PARAMETER;
    if (submit) {
        if (!G7_TRI_PROGRAM_OK(&cmd) || cmd.sequence || !cmd.count || cmd.count > G7_TRI_BATCH || (cmd.color >> 24) != 255u)
            return STATUS_INVALID_PARAMETER;
        for (UINT i = 0; i < cmd.count * 3u; ++i)
            if (!G7_TRI_XY_OK(cmd.xy[i])) return STATUS_INVALID_PARAMETER;
    } else if (!cmd.sequence || cmd.sequence > G7_TRI_MAX_FENCES) {
        return STATUS_INVALID_PARAMETER;
    }
    HANDLE pid = PsGetCurrentProcessId();
    UINT seq = cmd.sequence;
    ULONGLONG deadline = KeQueryInterruptTime() + 10000000ULL;
    for (UINT tries = 0; tries < 1000u; ++tries) {
        if (InterlockedCompareExchange(&a->triLock, 1, 0) == 0) {
            NTSTATUS result = STATUS_NOT_SUPPORTED;
            if (TRI_READ(G7_TRI_BASE) == G7_TRI_ID) {
                if (submit && cmd.program &&
                    (TRI_READ(G7_TRI_PROGRAM) != G7_TRI_SM2 ||
                     (cmd.program != G7_TRI_SM2 && TRI_READ(G7_TRI_SCALE_CAP) != G7_TRI_SCALED))) {
                    result = STATUS_NOT_SUPPORTED;
                } else if (submit) {
                    UINT next = TRI_READ(G7_TRI_REQUEST) + 1u;
                    result = STATUS_DEVICE_BUSY;
                    if (next && next <= G7_TRI_MAX_FENCES && TRI_READ(G7_TRI_AVAILABLE) >= cmd.count) {
                        TRI_WRITE(G7_TRI_COUNT, cmd.count);
                        TRI_WRITE(G7_TRI_COLOR, cmd.color);
                        TRI_WRITE(G7_TRI_PROGRAM, cmd.program);
                        TRI_WRITE(G7_TRI_DIFFUSE, cmd.diffuse);
                        TRI_WRITE(G7_TRI_ADD, cmd.add);
                        for (UINT i = 0; i < cmd.count * 3u; ++i)
                            TRI_WRITE(G7_TRI_XY + i * 4u, cmd.xy[i]);
                        TRI_WRITE(G7_TRI_REQUEST, next);
                        if (TRI_READ(G7_TRI_REQUEST) == next) {
                            UINT slot = G7_TRI_SLOT(next);
                            a->triOwner[slot] = pid;
                            a->triFence[slot] = next;
                            ((G7_TRI_COMMAND *)e->pPrivateDriverData)->sequence = next;
                            result = STATUS_SUCCESS;
                        }
                    }
                } else {
                    UINT slot = G7_TRI_SLOT(seq);
                    result = STATUS_INVALID_PARAMETER;
                    if (a->triOwner[slot] == pid && a->triFence[slot] == seq) {
                        result = STATUS_PENDING;
                        if (TRI_READ(G7_TRI_DONE) >= seq) {
                            result = STATUS_IO_DEVICE_ERROR;
                            TRI_WRITE(G7_TRI_SELECT, seq);
                            if (TRI_READ(G7_TRI_SELECT) == seq) {
                                G7_TRIANGLE *t = e->pPrivateDriverData;
                                for (UINT j = 0; j < G7_TRI_WORDS / 32u; ++j) {
                                    UINT bits = TRI_READ(G7_TRI_PRESENT + 4u * j);
                                    for (UINT b = 0; b < 32u; ++b) {
                                        UINT i = 32u * j + b;
                                        t->mask[i] = (bits & (1u << b)) ?
                                            TRI_READ(G7_TRI_READBACK + 4u * i) : 0;
                                    }
                                }
                                if (TRI_READ(G7_TRI_SELECT) == seq) {
                                    TRI_WRITE(G7_TRI_RELEASE, seq);
                                    a->triFence[slot] = 0;
                                    a->triOwner[slot] = NULL;
                                    result = STATUS_SUCCESS;
                                }
                            }
                        }
                    }
                }
            }
            InterlockedExchange(&a->triLock, 0);
            if (result != STATUS_PENDING) return result;
        }
        if (submit) return STATUS_DEVICE_BUSY;
        if (KeQueryInterruptTime() >= deadline) break;
        LARGE_INTEGER delay;
        delay.QuadPart = -10000; /* 1 ms */
        KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    return STATUS_IO_TIMEOUT;
}
#undef TRI_WRITE
#undef TRI_READ
#undef TRI_REG
