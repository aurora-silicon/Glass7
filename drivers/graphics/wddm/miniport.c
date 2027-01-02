/* Experimental Glass7 Win7 display miniport. Private test images only.
 * The Windows adapter owns one display source and one always-connected target.
 * This is a software implementation. DISPI controls the real guest scanout.
 */
#include <ntddk.h>
#include <dispmprt.h>
#include "g7_disp_helpers.h"
_Static_assert(FIELD_OFFSET(DRIVER_INITIALIZATION_DATA, DxgkDdiDescribePageTable) == 496,
               "Vista x64 DRIVER_INITIALIZATION_DATA size");
_Static_assert(sizeof(DRIVER_INITIALIZATION_DATA) == 568,
               "Win7 x64 DRIVER_INITIALIZATION_DATA size");
_Static_assert(FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion) == 336,
               "Vista x64 DXGK_DRIVERCAPS size");
_Static_assert(sizeof(DXGK_DRIVERCAPS) == 528,
               "Win7 x64 DXGK_DRIVERCAPS size");
#ifdef G7_LAB_TRIANGLE
#include "triangle.h"
#include "render_cmd.h"
#include "accel2d_abi.h"
#endif

// GPU offsets in this interval are backed by VidMm-locked guest pages, never
// by guest physical addresses supplied by a command stream. Increasing
// the mapping limit allocates a larger pointer table, not dedicated VRAM.
// BAR0 is 16-256 MiB (strictly below APERTURE_BASE). VidMm supplies pages as needed.
#define APERTURE_BASE 0x10000000u
#define APERTURE_BYTES (256u * 1024 * 1024)
#define APERTURE_PAGES (APERTURE_BYTES / PAGE_SIZE)
#define G7_WDDM_REG_REFRESH_HZ 0x5FCu

#ifdef G7_LAB_TRIANGLE
#define G7_DMA_PRIV_BYTES 32768u

typedef struct {
    BOOLEAN in_use;
    BOOLEAN maybe_gpu_dirty;
    UINT32  surf_id;
    UINT32  seg;
    UINT32  base;
    UINT32  first_page;
    UINT32  page_count; /* 4 KiB page count for seg 2; byte size for seg 1 */
    UINT32  width;
    UINT32  height;
    UINT32  pitch;
    UINT32  format;
    UINT32  pfn_hash;
    UINT64  last_use;
    BOOLEAN gdi_hash_valid;
    UINT64  gdi_hash_lo;
    UINT64  gdi_hash_hi;
} G7_2D_HOST_SLOT;
#else
#define G7_DMA_PRIV_BYTES 12288u
#endif

#ifdef G7_LAB_TRIANGLE
#define G7_KMD_RENDER3D_TYPES
#include "kmd_render3d.inc"
#endif

#define G7_MAX_MODES 24u

typedef struct {
    UINT w, h;
} G7_MODE;

typedef struct {
    DXGKRNL_INTERFACE k;
    PHYSICAL_ADDRESS base;
    ULONG bytes;
    USHORT *regs;
    UINT offset;
    UINT pref_w, pref_h;
    UINT cur_w, cur_h, cur_stride;
    UINT cur_total_w, cur_total_h;
    UINT max_hz, cur_hz;
    UINT mode_count;
    G7_MODE modes[G7_MAX_MODES];
    BOOLEAN mode, visible, irq, has_pci_irq;
    BOOLEAN disp_present;
    UINT32 disp_caps;
    UINT panel_w, panel_h, panel_notch_rows;
    BOOLEAN edid_valid;
    UCHAR edid[G7_EDID_BYTES];
    KSPIN_LOCK cur_lock;
    FAST_MUTEX cur_shape_mutex;
    BOOLEAN hw_cursor;
    PVOID cur_slab_raw;
    PUCHAR cur_slab;
    PHYSICAL_ADDRESS cur_slab_pa;
    UINT32 cur_active_slot;
    UINT32 cur_shape_w, cur_shape_h;
    UINT32 cur_x_hot, cur_y_hot;
    UINT32 cur_alpha_mode;
    INT cur_x, cur_y;
    BOOLEAN cur_visible, cur_shape_valid;
    UINT32 cur_kick_seq;
    KSPIN_LOCK finish_lock;
    volatile UINT completed;
#ifdef G7_LAB_TRIANGLE
    volatile UINT vsync_addr;
    volatile LONG triLock;
    HANDLE triOwner[G7_TRI_SLOTS];
    UINT triFence[G7_TRI_SLOTS];
    D3DDDI_GAMMA_RAMP_RGB256x3x16 gamma;
    BOOLEAN has_gamma;
    KSPIN_LOCK accel2d_lock;
    BOOLEAN accel2d;
    UINT32 accel2d_caps;
    UINT32 accel2d_seq;
    volatile LONG next_surf_id;
    PVOID accel2d_desc;
    PHYSICAL_ADDRESS accel2d_desc_pa;
    UINT32 *aperture_pfn;
    UINT64 accel2d_lru;
    G7_2D_HOST_SLOT accel2d_slots[G7_2D_MAX_SURFACES];
    KSPIN_LOCK render3d_lock;
    BOOLEAN render3d;
    UINT32 render3d_version;
    UINT32 render3d_caps;
    UINT32 render3d_seq;
    PVOID render3d_ring;
    PHYSICAL_ADDRESS render3d_ring_pa;
    UINT32 render3d_ring_bytes;
    PVOID render3d_stage;
    PHYSICAL_ADDRESS render3d_stage_pa;
    UINT32 render3d_stage_bytes;
    UINT64 render3d_lru;
    G7_3D_HOST_SLOT render3d_slots[G7_3D_MAX_SLOTS];
    G7_3D_WB_ENTRY render3d_wb[G7_3D_MAX_WRITEBACKS];
#endif
    PUCHAR fb;
    PUCHAR aperture[APERTURE_PAGES];
} ADAPTER;

static void g7_init_modes(ADAPTER *a);

#define G7_DISP_REG(a, off)        ((volatile ULONG *)((PUCHAR)(a)->regs + (off)))
#define G7_DISP_READ(a, off)       READ_REGISTER_ULONG(G7_DISP_REG((a), (off)))
#define G7_DISP_WRITE(a, off, val) WRITE_REGISTER_ULONG(G7_DISP_REG((a), (off)), (val))

static void g7_cur_sync_visibility_locked(ADAPTER *a) {
    if (!a->hw_cursor || !a->regs)
        return;
    BOOLEAN hw_vis = (a->cur_visible && a->cur_shape_valid && a->mode && a->visible)
                         ? TRUE
                         : FALSE;
    UINT32 ctrl = (hw_vis ? G7_CUR_CTRL_VISIBLE : 0u) |
                  ((a->cur_alpha_mode & 1u) ? G7_CUR_CTRL_PREMULT : 0u) |
                  ((a->cur_active_slot & 1u) << G7_CUR_CTRL_SLOT_SHIFT) |
                  ((a->cur_shape_w & 0xFFu) << G7_CUR_CTRL_W_SHIFT) |
                  ((a->cur_shape_h & 0xFFu) << G7_CUR_CTRL_H_SHIFT);
    G7_DISP_WRITE(a, G7_CUR_REG_POS, g7_cursor_pack_pos(a->cur_x, a->cur_y));
    G7_DISP_WRITE(a, G7_CUR_REG_CTRL, ctrl);
    KeMemoryBarrier();
    UINT32 seq = ++a->cur_kick_seq;
    if (seq == 0u)
        seq = ++a->cur_kick_seq;
    G7_DISP_WRITE(a, G7_CUR_REG_KICK, seq);
}

#ifdef G7_LAB_TRIANGLE
#define G7_2D_REG(a, off)        ((volatile ULONG *)((PUCHAR)(a)->regs + (off)))
#define G7_2D_READ(a, off)       READ_REGISTER_ULONG(G7_2D_REG((a), (off)))
#define G7_2D_WRITE(a, off, val) WRITE_REGISTER_ULONG(G7_2D_REG((a), (off)), (val))

static inline void g7_2d_pause(void) {
    __asm__ volatile("pause" ::: "memory");
}

static void g7_2d_latch_fault_locked(ADAPTER *a) {
    a->accel2d = FALSE;
    a->accel2d_caps = 0;
    RtlZeroMemory(a->accel2d_slots, sizeof(a->accel2d_slots));
}

static INT g7_2d_find_slot_locked(const ADAPTER *a, UINT32 surf_id) {
    if (surf_id == 0u)
        return -1;
    for (UINT i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
        if (a->accel2d_slots[i].in_use && a->accel2d_slots[i].surf_id == surf_id)
            return (INT)i;
    }
    return -1;
}

static UINT32 g7_2d_sync_op_locked(ADAPTER *a, UINT32 op, UINT32 arg) {
    if (!a->accel2d || !a->regs)
        return G7_2D_ERR_STATE;
    BOOLEAN use_ram = ((a->accel2d_caps & G7_2D_CAP_RAM_STATUS) != 0u && a->accel2d_desc != NULL)
                          ? TRUE
                          : FALSE;
    volatile UINT32 *ram_stat_p = use_ram
        ? (volatile UINT32 *)((PUCHAR)a->accel2d_desc + G7_2D_RAM_STATUS_OFF + 4u)
        : NULL;
    volatile UINT32 *ram_err_p = use_ram
        ? (volatile UINT32 *)((PUCHAR)a->accel2d_desc + G7_2D_RAM_STATUS_OFF + 8u)
        : NULL;
    if (use_ram) {
        *ram_stat_p = G7_2D_STATUS_PENDING;
        *ram_err_p = 0u;
    }
    G7_2D_WRITE(a, G7_2D_REG_SYNC_ARG, arg);
    KeMemoryBarrier();
    G7_2D_WRITE(a, G7_2D_REG_SYNC_OP, op);
    KeMemoryBarrier();
    ULONGLONG deadline = KeQueryInterruptTime() + 50000000ULL; /* 5s max */
    for (UINT spin = 0u; spin < 20000000u; ++spin) {
        ULONG st;
        if (use_ram) {
            st = (ULONG)(*ram_stat_p);
            if ((st == G7_2D_STATUS_PENDING || st == G7_2D_STATUS_BUSY) &&
                (spin & 4095u) == 4095u) {
                st = G7_2D_READ(a, G7_2D_REG_STATUS);
            }
        } else {
            st = G7_2D_READ(a, G7_2D_REG_STATUS);
        }
        if (st == G7_2D_STATUS_FAULT || st == G7_2D_STATUS_DISABLED) {
            if (use_ram)
                st = G7_2D_READ(a, G7_2D_REG_STATUS);
            if (st == G7_2D_STATUS_FAULT || st == G7_2D_STATUS_DISABLED) {
                g7_2d_latch_fault_locked(a);
                return G7_2D_ERR_GPU_FAULT;
            }
        }
        if (st != G7_2D_STATUS_PENDING && st != G7_2D_STATUS_BUSY) {
            KeMemoryBarrier();
            ULONG err = use_ram ? (ULONG)(*ram_err_p) : G7_2D_READ(a, G7_2D_REG_LAST_ERR);
            if (use_ram && err != G7_2D_OK)
                err = G7_2D_READ(a, G7_2D_REG_LAST_ERR);
            if (err == G7_2D_ERR_GPU_FAULT || err == G7_2D_ERR_GPU_TIMEOUT ||
                err == G7_2D_ERR_GPU_SUBMIT) {
                g7_2d_latch_fault_locked(a);
            }
            return err;
        }
        if ((spin & 255u) == 255u) {
            if (KeQueryInterruptTime() >= deadline)
                break;
            KeStallExecutionProcessor(10);
        }
        g7_2d_pause();
    }
    g7_2d_latch_fault_locked(a);
    return G7_2D_ERR_GPU_TIMEOUT;
}

static UINT32 g7_2d_sync_read(ADAPTER *a, UINT32 surf_id) {
    if (!a || !a->accel2d)
        return G7_2D_OK;
    KIRQL old_irql;
    UINT32 err = G7_2D_OK;
    KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
    if (a->accel2d) {
        if (surf_id == 0u) {
            BOOLEAN any_dirty = FALSE;
            for (UINT i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                if (a->accel2d_slots[i].in_use && a->accel2d_slots[i].maybe_gpu_dirty) {
                    any_dirty = TRUE;
                    break;
                }
            }
            if (any_dirty) {
                err = g7_2d_sync_op_locked(a, G7_2D_SYNC_FLUSH_ALL, 0u);
                if (err == G7_2D_OK) {
                    for (UINT i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
                        a->accel2d_slots[i].maybe_gpu_dirty = FALSE;
                        a->accel2d_slots[i].gdi_hash_valid = FALSE;
                    }
                }
            }
        } else {
            INT idx = g7_2d_find_slot_locked(a, surf_id);
            if (idx >= 0 && a->accel2d_slots[idx].maybe_gpu_dirty) {
                err = g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU, surf_id);
                if (err == G7_2D_OK || err == G7_2D_ERR_UNKNOWN_SURF) {
                    a->accel2d_slots[idx].maybe_gpu_dirty = FALSE;
                    a->accel2d_slots[idx].gdi_hash_valid = FALSE;
                    err = G7_2D_OK;
                }
            }
        }
    }
    KeReleaseSpinLock(&a->accel2d_lock, old_irql);
    return err;
}

static UINT32 g7_2d_mark_cpu_dirty(ADAPTER *a, UINT32 surf_id) {
    if (!a || !a->accel2d || surf_id == 0u)
        return G7_2D_OK;
    KIRQL old_irql;
    UINT32 err = G7_2D_OK;
    KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
    if (a->accel2d) {
        INT idx = g7_2d_find_slot_locked(a, surf_id);
        if (idx >= 0) {
            err = g7_2d_sync_op_locked(a, G7_2D_SYNC_FROM_CPU, surf_id);
            a->accel2d_slots[idx].maybe_gpu_dirty = FALSE;
            a->accel2d_slots[idx].gdi_hash_valid = FALSE;
            if (err == G7_2D_ERR_UNKNOWN_SURF)
                err = G7_2D_OK;
        }
    }
    KeReleaseSpinLock(&a->accel2d_lock, old_irql);
    return err;
}

static void g7_2d_unregister(ADAPTER *a, UINT32 surf_id) {
    if (!a || !a->accel2d || surf_id == 0u)
        return;
    KIRQL old_irql;
    KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
    if (a->accel2d) {
        INT idx = g7_2d_find_slot_locked(a, surf_id);
        if (idx >= 0) {
            (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER, surf_id);
            RtlZeroMemory(&a->accel2d_slots[idx], sizeof(a->accel2d_slots[idx]));
        }
    }
    KeReleaseSpinLock(&a->accel2d_lock, old_irql);
}

static void g7_2d_unmap_aperture_range(ADAPTER *a, UINT32 start_page, UINT32 page_count) {
    if (!a || !a->accel2d || page_count == 0u)
        return;
    UINT32 end_page = start_page + page_count;
    KIRQL old_irql;
    KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
    if (a->accel2d) {
        for (UINT i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            G7_2D_HOST_SLOT *s = &a->accel2d_slots[i];
            if (!s->in_use || s->seg != G7_2D_SEG_APERTURE)
                continue;
            UINT32 s_end = s->first_page + s->page_count;
            if (s->first_page < end_page && start_page < s_end) {
                if (s->maybe_gpu_dirty && a->accel2d)
                    (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU, s->surf_id);
                if (a->accel2d)
                    (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_UNREGISTER, s->surf_id);
                RtlZeroMemory(s, sizeof(*s));
            }
        }
    }
    KeReleaseSpinLock(&a->accel2d_lock, old_irql);
}

static void g7_2d_sync_range(ADAPTER *a, UINT32 seg, UINT32 base, UINT32 bytes,
                             BOOLEAN mark_cpu_dirty) {
    if (!a || !a->accel2d || bytes == 0u || (seg != 1u && seg != 2u))
        return;
    UINT32 r_start = 0u, r_end = 0u;
    if (seg == 1u) {
        r_start = base;
        r_end = (bytes <= 0xFFFFFFFFu - base) ? (base + bytes) : 0xFFFFFFFFu;
    } else {
        if (base < APERTURE_BASE || base >= APERTURE_BASE + APERTURE_BYTES)
            return;
        UINT32 rel = base - APERTURE_BASE;
        UINT32 max_b = APERTURE_BYTES - rel;
        if (bytes > max_b)
            bytes = max_b;
        r_start = rel >> PAGE_SHIFT;
        r_end = (UINT32)(((UINT64)rel + (UINT64)bytes + PAGE_SIZE - 1u) >> PAGE_SHIFT);
    }
    KIRQL old_irql;
    KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
    if (a->accel2d) {
        for (UINT i = 0u; i < G7_2D_MAX_SURFACES; ++i) {
            G7_2D_HOST_SLOT *s = &a->accel2d_slots[i];
            if (!s->in_use || s->seg != seg)
                continue;
            UINT32 s_start = (seg == 1u) ? s->base : s->first_page;
            UINT32 s_end = s_start + s->page_count;
            if (s_start < r_end && r_start < s_end) {
                if (mark_cpu_dirty) {
                    if (a->accel2d)
                        (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_FROM_CPU, s->surf_id);
                    s->maybe_gpu_dirty = FALSE;
                    s->gdi_hash_valid = FALSE;
                } else if (s->maybe_gpu_dirty) {
                    if (a->accel2d)
                        (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_TO_CPU, s->surf_id);
                    s->maybe_gpu_dirty = FALSE;
                    s->gdi_hash_valid = FALSE;
                }
            }
        }
    }
    KeReleaseSpinLock(&a->accel2d_lock, old_irql);
}
#define G7_KMD_RENDER3D_CORE
#include "kmd_render3d.inc"
#endif
static void trace(const char *s, ULONG value) {
#ifdef G7_QEMU_TRACE
#define dbgout(b) __asm__ volatile("outb %0,$0xe9" ::"a"((unsigned char)(b)))
    while (*s)
        dbgout(*s++);
    dbgout(' ');
    for (int n = 28; n >= 0; n -= 4)
        dbgout("0123456789abcdef"[(value >> n) & 15]);
    dbgout('\n');
#undef dbgout
#else
    (void)s;
    (void)value;
#endif
}
static NTSTATUS G7AddDevice(IN_CONST_PDEVICE_OBJECT p, OUT_PPVOID context) {
    ADAPTER *a = ExAllocatePoolWithTag(NonPagedPool, sizeof(*a), 'dW7G');
    trace("AddDevice", 0);
    if (!a)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(a, sizeof(*a));
    KeInitializeSpinLock(&a->finish_lock);
    KeInitializeSpinLock(&a->cur_lock);
    ExInitializeFastMutex(&a->cur_shape_mutex);
#ifdef G7_LAB_TRIANGLE
    KeInitializeSpinLock(&a->accel2d_lock);
    g7_3d_init_adapter(a);
    a->aperture_pfn = ExAllocatePoolWithTag(NonPagedPool, APERTURE_PAGES * sizeof(UINT32), 'pW7G');
    if (!a->aperture_pfn) {
        ExFreePoolWithTag(a, 'dW7G');
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(a->aperture_pfn, APERTURE_PAGES * sizeof(UINT32));
#endif
    *context = a;
    return STATUS_SUCCESS;
}
static NTSTATUS G7StartDevice(IN_CONST_PVOID ctx, IN_PDXGK_START_INFO start,
                              IN_PDXGKRNL_INTERFACE k, OUT_PULONG sources, OUT_PULONG children) {
    ADAPTER *a = ctx;
    DXGK_DEVICE_INFO info = {0};
    NTSTATUS status;
    PHYSICAL_ADDRESS regs = {0};
    trace("StartDevice", k->Version);
    RtlZeroMemory(&a->k, sizeof(a->k));
    {
        SIZE_T k_size = (k->Size && k->Size < sizeof(a->k)) ? k->Size : sizeof(a->k);
        RtlCopyMemory(&a->k, k, k_size);
    }
    status = k->DxgkCbGetDeviceInformation(k->DeviceHandle, &info);
    if (!NT_SUCCESS(status))
        return status;
    if (!info.TranslatedResourceList)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    a->has_pci_irq = FALSE;
    for (ULONG i = 0; i < info.TranslatedResourceList->Count; i++) {
        PCM_PARTIAL_RESOURCE_LIST list = &info.TranslatedResourceList->List[i].PartialResourceList;
        for (ULONG j = 0; j < list->Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[j];
            if (d->Type == CmResourceTypeInterrupt) {
                a->has_pci_irq = TRUE;
                continue;
            }
            if (d->Type != CmResourceTypeMemory)
                continue;
            trace("bar", d->u.Memory.Start.LowPart);
            trace("size", d->u.Memory.Length);
            if (d->u.Memory.Length >= (16u << 20) && d->u.Memory.Length <= (256u << 20)) {
                a->base = d->u.Memory.Start;
                a->bytes = d->u.Memory.Length;
            }
            if (d->u.Memory.Length == 4096)
                regs = d->u.Memory.Start;
        }
    }
    trace("pci_irq", a->has_pci_irq);
    if (!a->base.QuadPart || !regs.QuadPart)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    a->regs = MmMapIoSpace(regs, 4096, MmNonCached);
    if (!a->regs)
        return STATUS_INSUFFICIENT_RESOURCES;
    USHORT id = READ_REGISTER_USHORT(a->regs + 0x280);
    trace("dispi", id);
    if (id < 0xb0c0 || id > 0xb0c5) {
        MmUnmapIoSpace(a->regs, 4096);
        a->regs = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    a->fb = MmMapIoSpace(a->base, a->bytes, MmWriteCombined);
    if (!a->fb) {
        MmUnmapIoSpace(a->regs, 4096);
        a->regs = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
    a->irq = READ_REGISTER_ULONG(io) == 0x47375731u;
    a->max_hz = 60u;
    a->cur_hz = 60u;
    a->disp_present = FALSE;
    a->disp_caps = 0u;
    a->panel_w = 0u;
    a->panel_h = 0u;
    a->panel_notch_rows = 0u;
    a->edid_valid = FALSE;
    a->hw_cursor = FALSE;
    a->cur_slab_raw = NULL;
    a->cur_slab = NULL;
    a->cur_slab_pa.QuadPart = 0;
    a->cur_active_slot = 0u;
    a->cur_shape_w = 0u;
    a->cur_shape_h = 0u;
    a->cur_x_hot = 0u;
    a->cur_y_hot = 0u;
    a->cur_alpha_mode = 0u;
    a->cur_x = 0;
    a->cur_y = 0;
    a->cur_visible = FALSE;
    a->cur_shape_valid = FALSE;
    a->cur_kick_seq = 0u;
    a->visible = TRUE;
    if (a->irq) {
        WRITE_REGISTER_ULONG(io + 1, 3);
        WRITE_REGISTER_ULONG(io + 2, 1);
        ULONG hz = READ_REGISTER_ULONG(
            (volatile ULONG *)((PUCHAR)a->regs + G7_WDDM_REG_REFRESH_HZ));
        if (hz >= 60u && hz <= 240u) {
            a->max_hz = (UINT)hz;
            a->cur_hz = (UINT)hz;
        }
        ULONG dcaps = G7_DISP_READ(a, G7_DISP_REG_CAPS);
        ULONG dhz = (dcaps & G7_DISP_CAP_HZ_MASK) >> G7_DISP_CAP_HZ_SHIFT;
        if (dcaps != 0u && dcaps != 0xFFFFFFFFu &&
            ((dcaps & 0xFu) != 0u || (dhz >= 60u && dhz <= 240u))) {
            a->disp_present = TRUE;
            a->disp_caps = (UINT32)dcaps;
            if (dhz >= 60u && dhz <= 240u) {
                a->max_hz = (UINT)dhz;
                a->cur_hz = (UINT)dhz;
            }
            ULONG psize = G7_DISP_READ(a, G7_DISP_REG_PANEL_SIZE);
            ULONG notch = G7_DISP_READ(a, G7_DISP_REG_NOTCH_ROWS);
            if (psize != 0u && psize != 0xFFFFFFFFu && notch != 0xFFFFFFFFu) {
                UINT pw = (UINT)(psize & 0xFFFFu);
                UINT ph = (UINT)((psize >> 16) & 0xFFFFu);
                if (pw >= 640u && pw <= 6144u && ph >= 480u && ph <= 4096u &&
                    notch <= 128u && ph > notch + 480u) {
                    a->panel_w = pw;
                    a->panel_h = ph;
                    a->panel_notch_rows = (UINT)notch;
                }
            }
        }
    }
    trace("doorbell", a->irq);
    trace("max_hz", a->max_hz);
    trace("disp_caps", a->disp_caps);
    g7_init_modes(a);
    trace("pref_w", a->pref_w);
    trace("pref_h", a->pref_h);
    /* Synthesize a checksummed 128-byte EDID v1.3 block for real DCP panels and
     * PANEL=1 builds so Windows 7 sees true native timing and physical mm/DPI. */
#ifdef G7_PANEL
    if (g7_build_edid_v13(a->pref_w, a->pref_h, a->max_hz ? a->max_hz : 60u, a->edid))
        a->edid_valid = TRUE;
#else
    if (a->disp_present &&
        g7_build_edid_v13(a->pref_w, a->pref_h, a->max_hz ? a->max_hz : 60u, a->edid))
        a->edid_valid = TRUE;
#endif
    /* Allocate 128 KiB 16 KiB-aligned double-buffered hardware cursor slab when
     * firmware advertises G7_DISP_CAP_HW_CURSOR in BAR2 +0x680. */
    if (a->disp_present && (a->disp_caps & G7_DISP_CAP_HW_CURSOR) != 0u) {
        PHYSICAL_ADDRESS low = {0};
        PHYSICAL_ADDRESS high;
        PHYSICAL_ADDRESS boundary = {0};
        high.QuadPart = 0x00000FFFFFFFEFFFLL;
        SIZE_T alloc_sz = G7_CUR_SLAB_BYTES + G7_CUR_SLAB_ALIGN;
        PVOID raw = MmAllocateContiguousMemorySpecifyCache(
            alloc_sz, low, high, boundary, MmCached);
        if (raw) {
            PHYSICAL_ADDRESS raw_pa = MmGetPhysicalAddress(raw);
            UINT64 pa64 = (UINT64)raw_pa.QuadPart;
            UINT delta = (UINT)((G7_CUR_SLAB_ALIGN - (pa64 & (G7_CUR_SLAB_ALIGN - 1u))) &
                                (G7_CUR_SLAB_ALIGN - 1u));
            PHYSICAL_ADDRESS aligned_pa;
            aligned_pa.QuadPart = (LONGLONG)(pa64 + delta);
            PUCHAR slab = (PUCHAR)raw + delta;
            if (aligned_pa.QuadPart != 0 &&
                (aligned_pa.QuadPart & (G7_CUR_SLAB_ALIGN - 1u)) == 0) {
                RtlZeroMemory(slab, G7_CUR_SLAB_BYTES);
                KeMemoryBarrier();
                G7_DISP_WRITE(a, G7_CUR_REG_CTRL, 0u);
                G7_DISP_WRITE(a, G7_CUR_REG_SLAB_LO, aligned_pa.LowPart);
                G7_DISP_WRITE(a, G7_CUR_REG_SLAB_HI, (ULONG)aligned_pa.HighPart);
                KeMemoryBarrier();
                if (G7_DISP_READ(a, G7_CUR_REG_SLAB_LO) == aligned_pa.LowPart &&
                    G7_DISP_READ(a, G7_CUR_REG_SLAB_HI) == (ULONG)aligned_pa.HighPart) {
                    a->cur_slab_raw = raw;
                    a->cur_slab = slab;
                    a->cur_slab_pa = aligned_pa;
                    a->hw_cursor = TRUE;
                } else {
                    G7_DISP_WRITE(a, G7_CUR_REG_SLAB_LO, 0u);
                    G7_DISP_WRITE(a, G7_CUR_REG_SLAB_HI, 0u);
                    MmFreeContiguousMemorySpecifyCache(raw, alloc_sz, MmCached);
                }
            } else {
                MmFreeContiguousMemorySpecifyCache(raw, alloc_sz, MmCached);
            }
        }
    }
    trace("hw_cursor", a->hw_cursor);
#ifdef G7_LAB_TRIANGLE
    a->accel2d = FALSE;
    a->accel2d_caps = 0;
    a->accel2d_seq = 0;
    a->accel2d_lru = 0;
    RtlZeroMemory(a->accel2d_slots, sizeof(a->accel2d_slots));
    {
        KIRQL old_irql;
        KeAcquireSpinLock(&a->cur_lock, &old_irql);
        if (a->hw_cursor && a->regs) {
            G7_DISP_WRITE(a, G7_CUR_REG_CTRL, 0u);
            KeMemoryBarrier();
            G7_DISP_WRITE(a, G7_CUR_REG_KICK, ++a->cur_kick_seq ? a->cur_kick_seq : 1u);
            G7_DISP_WRITE(a, G7_CUR_REG_SLAB_LO, 0u);
            G7_DISP_WRITE(a, G7_CUR_REG_SLAB_HI, 0u);
        }
        a->hw_cursor = FALSE;
        a->cur_visible = FALSE;
        a->cur_shape_valid = FALSE;
        KeReleaseSpinLock(&a->cur_lock, old_irql);
        if (a->cur_slab_raw) {
            MmFreeContiguousMemorySpecifyCache(
                a->cur_slab_raw, G7_CUR_SLAB_BYTES + G7_CUR_SLAB_ALIGN, MmCached);
            a->cur_slab_raw = NULL;
            a->cur_slab = NULL;
            a->cur_slab_pa.QuadPart = 0;
        }
    }
    a->disp_present = FALSE;
    a->disp_caps = 0u;
    a->panel_w = 0u;
    a->panel_h = 0u;
    a->panel_notch_rows = 0u;
    a->edid_valid = FALSE;
    if (a->irq && a->regs) {
        ULONG id2d = G7_2D_READ(a, G7_2D_REG_BASE);
        ULONG caps2d = G7_2D_READ(a, G7_2D_REG_CAPS);
        ULONG st2d = G7_2D_READ(a, G7_2D_REG_STATUS);
        ULONG ver2d = (caps2d & G7_2D_CAP_VER_MASK) >> G7_2D_CAP_VER_SHIFT;
        if (id2d == G7_2D_ID && ver2d == G7_2D_ABI_VERSION &&
            (caps2d & G7_2D_CAP_BLT) != 0u &&
            st2d != G7_2D_STATUS_DISABLED && st2d != G7_2D_STATUS_FAULT) {
            PHYSICAL_ADDRESS low = {0};
            PHYSICAL_ADDRESS high;
            PHYSICAL_ADDRESS boundary = {0};
            high.QuadPart = 0xFFFFFFFFULL;
            PVOID desc = MmAllocateContiguousMemorySpecifyCache(
                G7_2D_DESC_PAGE_BYTES, low, high, boundary, MmCached);
            if (desc) {
                PHYSICAL_ADDRESS pa = MmGetPhysicalAddress(desc);
                if (pa.QuadPart != 0 && (pa.LowPart & (PAGE_SIZE - 1u)) == 0u) {
                    RtlZeroMemory(desc, G7_2D_DESC_PAGE_BYTES);
                    KeMemoryBarrier();
                    G7_2D_WRITE(a, G7_2D_REG_DESC_LO, pa.LowPart);
                    G7_2D_WRITE(a, G7_2D_REG_DESC_HI, (ULONG)pa.HighPart);
                    KeMemoryBarrier();
                    if (G7_2D_READ(a, G7_2D_REG_DESC_LO) == pa.LowPart &&
                        G7_2D_READ(a, G7_2D_REG_DESC_HI) == (ULONG)pa.HighPart) {
                        a->accel2d_desc = desc;
                        a->accel2d_desc_pa = pa;
                        a->accel2d_seq = G7_2D_READ(a, G7_2D_REG_DONE_SEQ);
                        a->accel2d_caps = caps2d;
                        a->accel2d = TRUE;
                    } else {
                        G7_2D_WRITE(a, G7_2D_REG_DESC_LO, 0);
                        G7_2D_WRITE(a, G7_2D_REG_DESC_HI, 0);
                        MmFreeContiguousMemorySpecifyCache(desc, G7_2D_DESC_PAGE_BYTES, MmCached);
                    }
                } else {
                    MmFreeContiguousMemorySpecifyCache(desc, G7_2D_DESC_PAGE_BYTES, MmCached);
                }
            }
        }
    }
    trace("accel2d", a->accel2d ? a->accel2d_caps : 0);
    g7_3d_start(a);
    trace("render3d", a->render3d ? a->render3d_caps : 0);
#endif
    *sources = 1;
    *children = 1;
    return STATUS_SUCCESS;
}
static NTSTATUS G7StopDevice(IN_CONST_PVOID ctx) {
    ADAPTER *a = ctx;
    trace("StopDevice", 0);
#ifdef G7_LAB_TRIANGLE
    g7_3d_stop(a);
    {
        KIRQL old_irql;
        KeAcquireSpinLock(&a->accel2d_lock, &old_irql);
        if (a->accel2d && a->regs) {
            (void)g7_2d_sync_op_locked(a, G7_2D_SYNC_FLUSH_ALL, 0u);
            G7_2D_WRITE(a, G7_2D_REG_DESC_LO, 0);
            G7_2D_WRITE(a, G7_2D_REG_DESC_HI, 0);
        }
        a->accel2d = FALSE;
        a->accel2d_caps = 0;
        RtlZeroMemory(a->accel2d_slots, sizeof(a->accel2d_slots));
        KeReleaseSpinLock(&a->accel2d_lock, old_irql);
        if (a->accel2d_desc) {
            MmFreeContiguousMemorySpecifyCache(a->accel2d_desc, G7_2D_DESC_PAGE_BYTES, MmCached);
            a->accel2d_desc = NULL;
            a->accel2d_desc_pa.QuadPart = 0;
        }
        if (a->aperture_pfn)
            RtlZeroMemory(a->aperture_pfn, APERTURE_PAGES * sizeof(UINT32));
    }
#endif
    {
        KIRQL old_irql;
        KeAcquireSpinLock(&a->cur_lock, &old_irql);
        if (a->hw_cursor && a->regs) {
            G7_DISP_WRITE(a, G7_CUR_REG_CTRL, 0u);
            KeMemoryBarrier();
            G7_DISP_WRITE(a, G7_CUR_REG_KICK, ++a->cur_kick_seq ? a->cur_kick_seq : 1u);
            G7_DISP_WRITE(a, G7_CUR_REG_SLAB_LO, 0u);
            G7_DISP_WRITE(a, G7_CUR_REG_SLAB_HI, 0u);
        }
        a->hw_cursor = FALSE;
        a->cur_visible = FALSE;
        a->cur_shape_valid = FALSE;
        KeReleaseSpinLock(&a->cur_lock, old_irql);
        if (a->cur_slab_raw) {
            MmFreeContiguousMemorySpecifyCache(
                a->cur_slab_raw, G7_CUR_SLAB_BYTES + G7_CUR_SLAB_ALIGN, MmCached);
            a->cur_slab_raw = NULL;
            a->cur_slab = NULL;
            a->cur_slab_pa.QuadPart = 0;
        }
    }
    a->disp_present = FALSE;
    a->disp_caps = 0u;
    a->panel_w = 0u;
    a->panel_h = 0u;
    a->panel_notch_rows = 0u;
    a->edid_valid = FALSE;
    if (a->irq && a->regs) {
        if (a->max_hz > 60u) {
            WRITE_REGISTER_ULONG(
                (volatile ULONG *)((PUCHAR)a->regs + G7_WDDM_REG_REFRESH_HZ), a->max_hz);
        }
        volatile ULONG *io = (volatile ULONG *)((PUCHAR)a->regs + 0x600);
        WRITE_REGISTER_ULONG(io + 2, 0);
        WRITE_REGISTER_ULONG(io + 1, 3);
    }
    a->irq = FALSE;
    a->max_hz = 60u;
    a->cur_hz = 60u;
#ifdef G7_LAB_TRIANGLE
    a->vsync_addr = 0;
    a->has_gamma = FALSE;
    RtlZeroMemory(&a->gamma, sizeof(a->gamma));
#endif
    if (a->fb)
        MmUnmapIoSpace(a->fb, a->bytes);
    a->fb = NULL;
    if (a->regs)
        MmUnmapIoSpace(a->regs, 4096);
    a->regs = NULL;
    return STATUS_SUCCESS;
}
static NTSTATUS G7RemoveDevice(IN_CONST_PVOID ctx) {
    trace("RemoveDevice", 0);
    G7StopDevice(ctx);
#ifdef G7_LAB_TRIANGLE
    ADAPTER *a = ctx;
    if (a->aperture_pfn) {
        ExFreePoolWithTag(a->aperture_pfn, 'pW7G');
        a->aperture_pfn = NULL;
    }
#endif
    ExFreePoolWithTag(ctx, 'dW7G');
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryChildRelations(IN_CONST_PVOID ctx, PDXGK_CHILD_DESCRIPTOR desc, ULONG size) {
    trace("ChildRelations", size);
    if (size < sizeof(*desc) * 2)
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(desc, size);
    desc->ChildDeviceType = TypeVideoOutput;
    desc->ChildUid = 0;
    desc->ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    desc->ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    desc->ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryChildStatus(IN_CONST_PVOID ctx, INOUT_PDXGK_CHILD_STATUS child,
                                   IN_BOOLEAN nd) {
    trace("ChildStatus", child->Type);
    if (child->ChildUid != 0 || child->Type != StatusConnection)
        return STATUS_NOT_SUPPORTED;
    child->HotPlug.Connected = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryDeviceDescriptor(IN_CONST_PVOID ctx, IN_ULONG uid,
                                        INOUT_PDXGK_DEVICE_DESCRIPTOR desc) {
    const ADAPTER *a = ctx;
    trace("Descriptor", uid);
    if (!a || !desc || uid != 0u || !desc->DescriptorBuffer || desc->DescriptorLength == 0u)
        return STATUS_INVALID_PARAMETER;
    if (!a->edid_valid)
        return STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
    if (desc->DescriptorOffset >= G7_EDID_BYTES)
        return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    ULONG rem = G7_EDID_BYTES - desc->DescriptorOffset;
    if (rem > desc->DescriptorLength)
        rem = desc->DescriptorLength;
    RtlCopyMemory(desc->DescriptorBuffer, a->edid + desc->DescriptorOffset, rem);
    desc->DescriptorLength = rem;
    return STATUS_SUCCESS;
}
static NTSTATUS G7SetPowerState(IN_CONST_PVOID ctx, IN_ULONG uid, IN_DEVICE_POWER_STATE state,
                                IN_POWER_ACTION action) {
    trace("Power", state);
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryAdapterInfo(IN_CONST_HANDLE ctx, IN_CONST_PDXGKARG_QUERYADAPTERINFO q) {
    ADAPTER *a = ctx;
    trace("AdapterInfo", q->Type);
    trace("bytes", q->OutputDataSize);
    if (!q->pOutputData)
        return STATUS_INVALID_PARAMETER;
    if (q->Type == DXGKQAITYPE_DRIVERCAPS) {
        DXGK_DRIVERCAPS *caps = q->pOutputData;
        if (q->OutputDataSize < FIELD_OFFSET(DXGK_DRIVERCAPS, WDDMVersion))
            return STATUS_BUFFER_TOO_SMALL;
        BOOLEAN win7_caps = (a->k.Version >= DXGKDDI_INTERFACE_VERSION_WIN7 &&
                             q->OutputDataSize >= sizeof(*caps))
                                ? TRUE
                                : FALSE;
        /* Zero the full caller-provided buffer so Vista (336 B), Win7 (528 B), and
         * Win8/8.1 (WDDM 1.2/1.3 >528 B) never see uninitialized trailing capability bits. */
        RtlZeroMemory(q->pOutputData, q->OutputDataSize);
        /* Match UINT32 aperture_pfn wire ceiling (max valid PFN 0xFFFFFFFE < sentinel
         * 0xFFFFFFFFu; 16 TiB - 4 KiB) so VidMm maps >=4 GiB HighMem Segment 2 Aperture
         * pages directly instead of allocating disconnected <4 GiB bounce buffers. */
        caps->HighestAcceptableAddress.QuadPart = 0x00000FFFFFFFEFFFLL;
        caps->MaxAllocationListSlotId = 255;
        caps->GpuEngineTopology.NbAsymetricProcessingNodes = 1;
        caps->SchedulingCaps.MultiEngineAware = 1;
        caps->ApertureSegmentCommitLimit = APERTURE_BYTES;
        if (a->hw_cursor) {
            caps->MaxPointerWidth = G7_CUR_MAX_DIM;
            caps->MaxPointerHeight = G7_CUR_MAX_DIM;
            caps->PointerCaps.Monochrome = 1;
            caps->PointerCaps.Color = 1;
            caps->PointerCaps.MaskedColor = 1;
        }
#ifdef G7_LAB_TRIANGLE
        caps->GammaRampCaps.Gamma_Rgb256x3x16 = 1;
        caps->FlipCaps.FlipImmediateMmIo = 1;
        if (a->irq) {
            caps->FlipCaps.FlipOnVSyncMmIo = 1;
            caps->FlipCaps.FlipOnVSyncWithNoWait = 1;
            caps->FlipCaps.FlipInterval = 1;
            caps->MaxQueuedFlipOnVSync = 1;
        }
#endif
        if (win7_caps) {
            caps->PresentationCaps.SupportKernelModeCommandBuffer = 1;
            caps->PresentationCaps.NoSameBitmapOverlappedBitBlt = 1;
            caps->PresentationCaps.NoSameBitmapAlphaBlend = 1;
            caps->PresentationCaps.NoSameBitmapStretchBlt = 1;
            caps->PresentationCaps.NoSameBitmapTransparentBlt = 1;
            caps->PresentationCaps.AlignmentShift = 2;
            caps->WDDMVersion = DXGKDDI_WDDMv1;
        }
        return STATUS_SUCCESS;
    }
    if (q->Type == DXGKQAITYPE_QUERYSEGMENT) {
        DXGK_QUERYSEGMENTOUT *seg = q->pOutputData;
        if (q->OutputDataSize < sizeof(*seg))
            return STATUS_BUFFER_TOO_SMALL;
        BOOLEAN vista_ded_sys = (a->k.Version < DXGKDDI_INTERFACE_VERSION_WIN7) ? TRUE : FALSE;
        UINT nb_seg = vista_ded_sys ? 3u : 2u;
        if (seg->pSegmentDescriptor) {
            DXGK_SEGMENTDESCRIPTOR *v = seg->pSegmentDescriptor;
            if (seg->NbSegment < nb_seg)
                return STATUS_INVALID_PARAMETER;
            RtlZeroMemory(v, sizeof(*v));
            v->CpuTranslatedAddress = a->base;
            v->Size = a->bytes;
            v->Flags.CpuVisible = 1;
            v++;
            RtlZeroMemory(v, sizeof(*v));
            v->BaseAddress.QuadPart = APERTURE_BASE;
            v->Size = APERTURE_BYTES;
            v->CommitLimit = APERTURE_BYTES;
            v->Flags.Aperture = 1;
            v->Flags.CacheCoherent = 1;
            if (vista_ded_sys) {
                /* Vista SP2 dwmapi.dll (ord 118) requires 0.5 * VideoMemorySize >= 5*W*H*4
                 * for transparent Aero Glass (19.2 MiB at 800x600x32, 77.2 MiB at 1728x1117x32),
                 * and WinSAT sets VideoMemorySize = DedicatedVideoMemory + DedicatedSystemMemory.
                 * Expose a 64 MiB PopulatedFromSystemMemory segment on WDDM 1.0 so BAR0 (16 MiB)
                 * + 64 MiB = 80 MiB without changing Win7/Win8.1's 2-segment layout or Segment 1/2 IDs. */
                v++;
                RtlZeroMemory(v, sizeof(*v));
                v->BaseAddress.QuadPart = APERTURE_BASE + APERTURE_BYTES;
                v->Size = 64u * 1024 * 1024;
                v->Flags.PopulatedFromSystemMemory = 1;
            }
        }
        seg->NbSegment = nb_seg;
        seg->PagingBufferSegmentId = 0;
        seg->PagingBufferSize = 65536;
        seg->PagingBufferPrivateDataSize = 0;
        return STATUS_SUCCESS;
    }
#ifdef G7_LAB_TRIANGLE
    if (q->Type == DXGKQAITYPE_UMDRIVERPRIVATE)
        return g7_3d_query_adapter_priv(a, q);
#endif
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS G7CreateDevice(IN_CONST_HANDLE a, INOUT_PDXGKARG_CREATEDEVICE d) {
    trace("CreateDevice", d->Flags.Value & 3);
    d->hDevice = a;
    return STATUS_SUCCESS;
}
static NTSTATUS G7DestroyDevice(IN_CONST_HANDLE device) {
    trace("DestroyDevice", 0);
    return STATUS_SUCCESS;
}
static NTSTATUS G7CreateContext(IN_CONST_HANDLE device, INOUT_PDXGKARG_CREATECONTEXT c) {
    trace("CreateContext", c->Flags.Value);
    if (c->NodeOrdinal)
        return STATUS_INVALID_PARAMETER;
    c->ContextInfo.DmaBufferSize = 65536;
    c->ContextInfo.DmaBufferSegmentSet = 0;
    c->ContextInfo.DmaBufferPrivateDataSize = G7_DMA_PRIV_BYTES;
    c->ContextInfo.AllocationListSize = 256;
    c->ContextInfo.PatchLocationListSize = 256;
    c->hContext = device;
    return STATUS_SUCCESS;
}
static NTSTATUS G7DestroyContext(IN_CONST_HANDLE ctx) {
    trace("DestroyContext", 0);
    return STATUS_SUCCESS;
}
static NTSTATUS G7QueryCurrentFence(IN_CONST_HANDLE a, INOUT_PDXGKARG_QUERYCURRENTFENCE q) {
    trace("Fence", q->NodeOrdinal);
    q->CurrentFence = ((ADAPTER *)a)->completed;
    return STATUS_SUCCESS;
}
#include "modes.inc"
#include "memory.inc"
#ifdef G7_LAB_TRIANGLE
#define G7_KMD_RENDER3D_DDI
#include "kmd_render3d.inc"
#endif
#include "present.inc"
#include "dispatch.inc"
NTSTATUS DriverEntry(PDRIVER_OBJECT object, PUNICODE_STRING key) {
    DRIVER_INITIALIZATION_DATA init = {0};
    RTL_OSVERSIONINFOEXW os = {0};
    os.dwOSVersionInfoSize = sizeof(os);
    if (!NT_SUCCESS(RtlGetVersion((PRTL_OSVERSIONINFOW)&os))) {
        RtlZeroMemory(&os, sizeof(os));
        os.dwOSVersionInfoSize = sizeof(RTL_OSVERSIONINFOW);
        (void)RtlGetVersion((PRTL_OSVERSIONINFOW)&os);
    }
    BOOLEAN is_vista = (os.dwMajorVersion == 6u && os.dwMinorVersion == 0u) ? TRUE : FALSE;
    if (is_vista) {
        init.Version = (os.wServicePackMajor >= 1u) ? DXGKDDI_INTERFACE_VERSION_VISTA_SP1
                                                    : DXGKDDI_INTERFACE_VERSION_VISTA;
    } else {
        init.Version = DXGKDDI_INTERFACE_VERSION_WIN7;
    }
    init.DxgkDdiAddDevice = G7AddDevice;
    init.DxgkDdiStartDevice = G7StartDevice;
    init.DxgkDdiStopDevice = G7StopDevice;
    init.DxgkDdiRemoveDevice = G7RemoveDevice;
    init.DxgkDdiDispatchIoRequest = G7DispatchIoRequest;
    init.DxgkDdiInterruptRoutine = G7InterruptRoutine;
    init.DxgkDdiDpcRoutine = G7DpcRoutine;
    init.DxgkDdiQueryChildRelations = G7QueryChildRelations;
    init.DxgkDdiQueryChildStatus = G7QueryChildStatus;
    init.DxgkDdiQueryDeviceDescriptor = G7QueryDeviceDescriptor;
    init.DxgkDdiSetPowerState = G7SetPowerState;
    init.DxgkDdiNotifyAcpiEvent = G7NotifyAcpiEvent;
    init.DxgkDdiResetDevice = G7ResetDevice;
    init.DxgkDdiUnload = G7Unload;
    init.DxgkDdiQueryInterface = G7QueryInterface;
    init.DxgkDdiQueryAdapterInfo = G7QueryAdapterInfo;
    init.DxgkDdiCreateDevice = G7CreateDevice;
    init.DxgkDdiCreateAllocation = G7CreateAllocation;
    init.DxgkDdiDestroyAllocation = G7DestroyAllocation;
    init.DxgkDdiDescribeAllocation = G7DescribeAllocation;
    init.DxgkDdiGetStandardAllocationDriverData = G7GetStandardAllocationDriverData;
    init.DxgkDdiAcquireSwizzlingRange = G7AcquireSwizzlingRange;
    init.DxgkDdiReleaseSwizzlingRange = G7ReleaseSwizzlingRange;
    init.DxgkDdiPatch = G7Patch;
    init.DxgkDdiSubmitCommand = G7SubmitCommand;
    init.DxgkDdiPreemptCommand = G7PreemptCommand;
    init.DxgkDdiBuildPagingBuffer = G7BuildPagingBuffer;
    init.DxgkDdiSetPalette = G7SetPalette;
    init.DxgkDdiSetPointerPosition = G7SetPointerPosition;
    init.DxgkDdiSetPointerShape = G7SetPointerShape;
    init.DxgkDdiResetFromTimeout = G7ResetFromTimeout;
    init.DxgkDdiRestartFromTimeout = G7RestartFromTimeout;
    init.DxgkDdiEscape = G7Escape;
    init.DxgkDdiCollectDbgInfo = G7CollectDbgInfo;
    init.DxgkDdiQueryCurrentFence = G7QueryCurrentFence;
    init.DxgkDdiIsSupportedVidPn = G7IsSupportedVidPn;
    init.DxgkDdiRecommendFunctionalVidPn = G7RecommendFunctionalVidPn;
    init.DxgkDdiEnumVidPnCofuncModality = G7EnumVidPnCofuncModality;
    init.DxgkDdiSetVidPnSourceAddress = G7SetVidPnSourceAddress;
    init.DxgkDdiSetVidPnSourceVisibility = G7SetVidPnSourceVisibility;
    init.DxgkDdiCommitVidPn = G7CommitVidPn;
    init.DxgkDdiUpdateActiveVidPnPresentPath = G7UpdateActiveVidPnPresentPath;
    init.DxgkDdiRecommendMonitorModes = G7RecommendMonitorModes;
    init.DxgkDdiRecommendVidPnTopology = G7RecommendVidPnTopology;
    init.DxgkDdiGetScanLine = G7GetScanLine;
    init.DxgkDdiStopCapture = G7StopCapture;
    init.DxgkDdiControlInterrupt = G7ControlInterrupt;
    init.DxgkDdiDestroyDevice = G7DestroyDevice;
    init.DxgkDdiOpenAllocation = G7OpenAllocation;
    init.DxgkDdiCloseAllocation = G7CloseAllocation;
    init.DxgkDdiRender = G7Render;
    init.DxgkDdiPresent = G7Present;
    init.DxgkDdiCreateContext = G7CreateContext;
    init.DxgkDdiDestroyContext = G7DestroyContext;
    if (!is_vista) {
        init.DxgkDdiRenderKm = G7RenderKm;
        init.DxgkDdiQueryVidPnHWCapability = G7QueryVidPnHWCapability;
    }

    trace("Entry", init.Version);
    NTSTATUS status = DxgkInitialize(object, key, &init);
    trace("DxgkInitialize", status);
    return status;
}
