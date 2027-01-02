/* SPDX-License-Identifier: MIT
 * Glass7 WDDM 1.1 Kernel-Mode Display Miniport (KMD) General 3D GPU Offload
 * (Render3D v2, BAR2 +0x640..+0x67C, 'G73D').
 *
 * Included in miniport.c under G7_LAB_TRIANGLE in three clean phases:
 *   1. G7_KMD_RENDER3D_TYPES — wire ABI, escape & DMA private structs (before ADAPTER)
 *   2. G7_KMD_RENDER3D_CORE  — BAR2 probe/ring/coherency helpers (after ADAPTER)
 *   3. G7_KMD_RENDER3D_DDI   — G7Render/G7Patch/G7SubmitCommand/G7Escape (after memory.inc)
 *
 * STRICT KERNEL INVARIANT:
 *   - ZERO float/double types or FP operations (-mno-sse -mno-mmx -mno-avx, zero _fltused).
 *   - Stack frames strictly < 1 KiB (zero __chkstk).
 *   - Never nest accel2d_lock and render3d_lock spinlocks.
 *   - Never write BAR2 +0x640..+0x67C unless BAR2 +0x640 == G7_3D_ID ("G73D").
 */

#ifdef G7_KMD_RENDER3D_TYPES
#undef G7_KMD_RENDER3D_TYPES

#if defined(__has_include)
#if __has_include("render3d_abi.h")
#include "render3d_abi.h"
#endif
#endif

#ifndef G7_RENDER3D_ABI_H
#error "render3d_abi.h is required to build kmd_render3d.inc"
#endif

/* Extended Segment 2 VidMm allocation type for 3D buffers, depth, DXT, cubemaps, and staging. */
#define G7_KMD_STDALLOC_3D_APERTURE 5u

/* Private adapter capability query payload (DXGKQAITYPE_UMDRIVERPRIVATE). */
#define G7_ADAPTER_PRIV_MAGIC       0x47375033u /* 'G7P3' */
#define G7_ADAPTER_PRIV_VERSION     1u

typedef struct {
    UINT32 magic;            /* G7_ADAPTER_PRIV_MAGIC */
    UINT32 abi_version;      /* G7_ADAPTER_PRIV_VERSION */
    UINT32 render3d_version; /* BAR2 +0x644 or 0 */
    UINT32 render3d_caps;    /* BAR2 +0x648 or 0 */
    UINT32 accel2d_caps;     /* BAR2 +0x614 or 0 */
    UINT32 ring_bytes;       /* <= G7_3D_RING_MAX_BYTES or 0 */
    UINT32 stage_bytes;      /* KMD contiguous DMA staging capacity */
    UINT32 reserved;
} G7_ADAPTER_PRIVATE_DATA;
C_ASSERT(sizeof(G7_ADAPTER_PRIVATE_DATA) == 32u);

/* Render3D coherency & telemetry escape ('G73S', 32 B, disjoint from G72S=24 B & G7T3). */
#define G7_3D_SYNC_MAGIC         0x47373353u /* 'G73S' */
#define G7_3D_ESC_QUERY_CAPS     1u
#define G7_3D_ESC_SYNC_READ      2u
#define G7_3D_ESC_MARK_CPU_DIRTY 3u
#define G7_3D_ESC_DISCARD_RES    4u
#define G7_3D_ESC_STATS          5u

typedef struct {
    UINT32 magic;       /* G7_3D_SYNC_MAGIC */
    UINT32 op;          /* G7_3D_ESC_* */
    UINT32 hAllocation; /* D3DKMT_HANDLE (0 => flush all on SYNC_READ) */
    UINT32 res_id;      /* Non-alloc resource ID (for DISCARD_RES) */
    UINT32 res_kind;    /* G7_3D_RES_KIND_* (for DISCARD_RES) */
    UINT32 caps_out;    /* out: live G7_3D_CAP_* */
    UINT32 status_out;  /* out: G7_3D_OK or G7_3D_ERR_* */
    UINT32 arg_out;     /* out: live draw_count (for STATS) */
} G7_3D_SYNC_ESCAPE;
C_ASSERT(sizeof(G7_3D_SYNC_ESCAPE) == 32u);

/* UMD -> KMD Render3D pfnRenderCb command framing + GPA relocation table. */
#define G7_PRIV_MAGIC_RENDER3D     0x44333747u /* 'G73D' */
#define G7_RENDER_3D_MAX_ALLOCS    64u
#define G7_RENDER_3D_MAX_RELOCS    256u
#define G7_RENDER_3D_MAX_OP_BYTES  20480u
#define G7_RENDER_3D_NO_ALLOC      0xFFFFFFFFu

#define G7_R3D_RELOC_FLAG_WRITE     (1u << 0) /* Allocation is written by GPU */
#define G7_R3D_RELOC_FLAG_READ      (1u << 1) /* GPU reads guest RAM via GPA */
#define G7_R3D_RELOC_FLAG_WRITEBACK (1u << 2) /* GPU writes guest RAM via GPA in this batch */
#define G7_R3D_RELOC_FLAGS_VALID    0x00000007u

typedef struct {
    UINT32 magic;       /* G7_RENDER_3D_MAGIC ("G7D3") */
    UINT32 version;     /* G7_RENDER_3D_VERSION (1) */
    UINT32 batch_flags; /* G7_3D_BATCH_FLAG_* */
    UINT32 op_count;    /* 1 .. G7_3D_MAX_OPS_PER_BATCH */
    UINT32 op_bytes;    /* 8-byte aligned byte length of packed G7_3D_CMD_* stream */
    UINT32 reloc_count; /* 0 .. G7_RENDER_3D_MAX_RELOCS */
    UINT32 reserved[2]; /* Must be 0 */
} G7_RENDER_3D_UMD_HDR;
C_ASSERT(sizeof(G7_RENDER_3D_UMD_HDR) == 32u);

typedef struct {
    UINT32 op_gpa_offset; /* Byte offset inside ops[] of a legal uint64_t *_gpa field */
    UINT32 alloc_idx;     /* UMD: pAllocationList index; KMD: priv->allocs[] index */
    UINT32 alloc_offset;  /* Byte offset within allocation */
    UINT32 byte_size;     /* Byte length of referenced guest range */
    UINT32 flags;         /* G7_R3D_RELOC_FLAG_* */
    UINT32 reserved;      /* Must be 0 */
} G7_RENDER_3D_RELOC;
C_ASSERT(sizeof(G7_RENDER_3D_RELOC) == 24u);

typedef struct {
    UINT32 alloc_idx;
    UINT32 surf_id;
    UINT32 width;
    UINT32 height;
    UINT32 pitch;
    UINT32 byte_size;
    UINT32 rt_fmt;    /* G7_3D_RT_FMT_* (0 if non-RT buffer/texture) */
    UINT32 seg;       /* 1 or 2 */
    UINT32 base;      /* PhysicalAddress.LowPart */
    UINT32 flags;     /* bit0: is_write, bit1: is_gdi, bit2: is_color_rt */
} G7_R3D_PRIV_ALLOC;
C_ASSERT(sizeof(G7_R3D_PRIV_ALLOC) == 40u);

#define G7_R3D_ALLOC_FLAG_WRITE    (1u << 0)
#define G7_R3D_ALLOC_FLAG_GDI      (1u << 1)
#define G7_R3D_ALLOC_FLAG_COLOR_RT (1u << 2)

typedef struct {
    UINT32             magic;       /* G7_PRIV_MAGIC_RENDER3D */
    UINT32             batch_flags; /* G7_3D_BATCH_FLAG_* */
    UINT32             alloc_count; /* 0 .. G7_RENDER_3D_MAX_ALLOCS */
    UINT32             op_count;    /* 1 .. G7_3D_MAX_OPS_PER_BATCH */
    UINT32             op_bytes;    /* <= G7_RENDER_3D_MAX_OP_BYTES, 8-B aligned */
    UINT32             reloc_count; /* 0 .. G7_RENDER_3D_MAX_RELOCS */
    G7_R3D_PRIV_ALLOC  allocs[G7_RENDER_3D_MAX_ALLOCS];
    G7_RENDER_3D_RELOC relocs[G7_RENDER_3D_MAX_RELOCS];
    UCHAR              ops[G7_RENDER_3D_MAX_OP_BYTES];
} G7_RENDER3D_PRIV;
C_ASSERT(sizeof(G7_RENDER3D_PRIV) <= G7_DMA_PRIV_BYTES);

#define G7_3D_MAX_SLOTS      64u
#define G7_3D_MAX_WRITEBACKS 8u

typedef struct {
    BOOLEAN in_use;
    BOOLEAN maybe_gpu_dirty;
    BOOLEAN is_gdi;
    UCHAR   pad;
    UINT32  surf_id;
    UINT32  seg;
    UINT32  base;
    UINT32  first_page;
    UINT32  page_count;
    UINT32  byte_off;
    UINT32  width;
    UINT32  height;
    UINT32  pitch;
    UINT32  rt_fmt;
    UINT32  pfn_hash;
    UINT64  last_use;
} G7_3D_HOST_SLOT;

typedef struct {
    UINT32 first_page;
    UINT32 byte_off;
    UINT32 byte_size;
    UINT32 stage_off;
} G7_3D_WB_ENTRY;

#endif /* G7_KMD_RENDER3D_TYPES */

/* ============================================================================
 * Phase 2: BAR2 MMIO probe, contiguous ring/staging, and coherency engine
 * ============================================================================ */
#ifdef G7_KMD_RENDER3D_CORE
#undef G7_KMD_RENDER3D_CORE

#define G7_3D_REG(a, off)        ((volatile ULONG *)((PUCHAR)(a)->regs + (off)))
#define G7_3D_READ(a, off)       READ_REGISTER_ULONG(G7_3D_REG((a), (off)))
#define G7_3D_WRITE(a, off, val) WRITE_REGISTER_ULONG(G7_3D_REG((a), (off)), (val))

static inline void g7_3d_pause(void) {
    __asm__ volatile("pause" ::: "memory");
}

static UINT32 g7_3d_rt_fmt_from_d3d(D3DDDIFORMAT fmt) {
    if (fmt == D3DDDIFMT_A8R8G8B8)
        return G7_3D_RT_FMT_BGRA8;
    if (fmt == D3DDDIFMT_X8R8G8B8)
        return G7_3D_RT_FMT_XRGB8;
    if (fmt == D3DDDIFMT_D24S8)
        return G7_3D_RT_FMT_D24S8;
    if (fmt == D3DDDIFMT_D24X8 || fmt == D3DDDIFMT_D16 || fmt == D3DDDIFMT_D16_LOCKABLE)
        return G7_3D_RT_FMT_D32F;
    return G7_3D_RT_FMT_NONE;
}

static void g7_3d_latch_fault_locked(ADAPTER *a) {
    if (a->regs && a->render3d) {
        G7_3D_WRITE(a, G7_3D_REG_RESET, G7_3D_RESET_MAGIC);
        KeMemoryBarrier();
    }
    a->render3d = FALSE;
    a->render3d_caps = 0u;
    a->render3d_version = 0u;
    RtlZeroMemory(a->render3d_slots, sizeof(a->render3d_slots));
}

static INT g7_3d_find_slot_locked(const ADAPTER *a, UINT32 surf_id) {
    if (surf_id == 0u)
        return -1;
    for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
        if (a->render3d_slots[i].in_use && a->render3d_slots[i].surf_id == surf_id)
            return (INT)i;
    }
    return -1;
}

static BOOLEAN g7_3d_aperture_inspect(const ADAPTER *a, UINT32 base, UINT32 alloc_off,
                                      UINT32 byte_size,
                                      UINT32 *out_first_page, UINT32 *out_byte_off,
                                      UINT32 *out_pfn_count, UINT32 *out_pfn_hash,
                                      BOOLEAN *out_contiguous, UINT64 *out_contig_gpa) {
    if (!a || !a->aperture_pfn || byte_size == 0u ||
        base < APERTURE_BASE || base >= APERTURE_BASE + APERTURE_BYTES)
        return FALSE;
    UINT64 rel64 = (UINT64)(base - APERTURE_BASE) + (UINT64)alloc_off;
    if (rel64 >= (UINT64)APERTURE_BYTES || (UINT64)byte_size > (UINT64)APERTURE_BYTES - rel64)
        return FALSE;
    UINT32 rel = (UINT32)rel64;
    UINT32 first_page = rel >> PAGE_SHIFT;
    UINT32 byte_off = rel & (PAGE_SIZE - 1u);
    UINT64 span = (UINT64)byte_off + (UINT64)byte_size;
    UINT32 pfn_count = (UINT32)((span + PAGE_SIZE - 1u) >> PAGE_SHIFT);
    if (pfn_count == 0u || first_page >= APERTURE_PAGES || pfn_count > APERTURE_PAGES - first_page)
        return FALSE;

    UINT32 h = 2166136261u;
    UINT32 pfn0 = 0u;
    BOOLEAN contig = TRUE;
    for (UINT32 i = 0u; i < pfn_count; ++i) {
        UINT32 pfn = a->aperture_pfn[first_page + i];
        if (!a->aperture[first_page + i] || pfn == 0xFFFFFFFFu)
            return FALSE;
        if (i == 0u)
            pfn0 = pfn;
        else if (pfn != pfn0 + i)
            contig = FALSE;
        h = (h ^ pfn) * 16777619u;
    }

    *out_first_page = first_page;
    *out_byte_off = byte_off;
    *out_pfn_count = pfn_count;
    *out_pfn_hash = h;
    *out_contiguous = contig;
    *out_contig_gpa = contig ? (((UINT64)pfn0 << PAGE_SHIFT) + (UINT64)byte_off) : 0ull;
    return TRUE;
}

static void g7_3d_aperture_copy_to_linear(const ADAPTER *a, UINT32 first_page, UINT32 byte_off,
                                          PUCHAR dst, UINT32 byte_size) {
    UINT32 done = 0u;
    UINT32 page = first_page;
    UINT32 off = byte_off;
    while (done < byte_size) {
        UINT32 chunk = PAGE_SIZE - off;
        if (chunk > byte_size - done)
            chunk = byte_size - done;
        RtlCopyMemory(dst + done, a->aperture[page] + off, chunk);
        done += chunk;
        page++;
        off = 0u;
    }
}

static void g7_3d_aperture_copy_from_linear(const ADAPTER *a, UINT32 first_page, UINT32 byte_off,
                                            const UCHAR *src, UINT32 byte_size) {
    UINT32 done = 0u;
    UINT32 page = first_page;
    UINT32 off = byte_off;
    while (done < byte_size) {
        UINT32 chunk = PAGE_SIZE - off;
        if (chunk > byte_size - done)
            chunk = byte_size - done;
        RtlCopyMemory(a->aperture[page] + off, src + done, chunk);
        done += chunk;
        page++;
        off = 0u;
    }
}

static UINT32 g7_3d_ring_kick_locked(ADAPTER *a, UINT32 total_bytes) {
    if (!a->render3d || !a->render3d_ring || !a->regs)
        return G7_3D_ERR_STATE;
    BOOLEAN use_ram = ((a->render3d_caps & G7_3D_CAP_RAM_STATUS) != 0u &&
                       a->render3d_ring_bytes >= G7_3D_RAM_STATUS_OFF + 16u)
                          ? TRUE
                          : FALSE;
    UINT32 ring_limit = use_ram ? G7_3D_RAM_STATUS_OFF : a->render3d_ring_bytes;
    if (total_bytes < sizeof(G7_3D_CMD_HEADER) || total_bytes > ring_limit)
        return G7_3D_ERR_BOUNDS;

    ULONG cur_done = use_ram ? a->render3d_seq : G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
    UINT32 next_seq = (UINT32)cur_done + 1u;
    if (next_seq == 0u)
        next_seq = 1u;

    G7_3D_CMD_HEADER *hdr = (G7_3D_CMD_HEADER *)a->render3d_ring;
    hdr->seq = next_seq;

    /* Final atomic ABI validation in kernel memory before touching BAR2 DOORBELL. */
    UINT32 v_err = g7_3d_validate_batch(a->render3d_ring, total_bytes, NULL);
    if (v_err != G7_3D_OK)
        return v_err;

    volatile UINT32 *ram_done_p = use_ram
        ? (volatile UINT32 *)((PUCHAR)a->render3d_ring + G7_3D_RAM_STATUS_OFF + 0u)
        : NULL;
    volatile UINT32 *ram_stat_p = use_ram
        ? (volatile UINT32 *)((PUCHAR)a->render3d_ring + G7_3D_RAM_STATUS_OFF + 4u)
        : NULL;
    volatile UINT32 *ram_err_p = use_ram
        ? (volatile UINT32 *)((PUCHAR)a->render3d_ring + G7_3D_RAM_STATUS_OFF + 8u)
        : NULL;
    if (use_ram) {
        *ram_stat_p = G7_3D_STATUS_BUSY;
        *ram_err_p = 0u;
    }

    KeMemoryBarrier();
    G7_3D_WRITE(a, G7_3D_REG_RING_BYTES, total_bytes);
    KeMemoryBarrier();
    G7_3D_WRITE(a, G7_3D_REG_DOORBELL, next_seq);
    KeMemoryBarrier();

    ULONGLONG deadline = KeQueryInterruptTime() + 50000000ULL; /* 5s max */
    for (UINT spin = 0u; spin < 20000000u; ++spin) {
        ULONG st = use_ram ? (ULONG)(*ram_stat_p) : G7_3D_READ(a, G7_3D_REG_STATUS);
        if ((st & G7_3D_STATUS_BUSY) != 0u && (st & G7_3D_STATUS_FAULT) == 0u) {
            if ((spin & 255u) == 255u) {
                if (KeQueryInterruptTime() >= deadline)
                    break;
                KeStallExecutionProcessor(10);
            }
            g7_3d_pause();
            continue;
        }
        KeMemoryBarrier();
        ULONG done = use_ram ? (ULONG)(*ram_done_p) : G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
        if ((st & G7_3D_STATUS_FAULT) != 0u && (st & G7_3D_STATUS_IDLE) != 0u) {
            /* Host soft-reject (e.g. unsupported shader/PSO/vdecl): keep G73D alive. */
            if (use_ram)
                a->render3d_seq = G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
            ULONG err = use_ram ? G7_3D_READ(a, G7_3D_REG_LAST_ERR)
                                : G7_3D_READ(a, G7_3D_REG_LAST_ERR);
            return err ? (UINT32)err : G7_3D_ERR_ENCODE;
        }
        if ((st & G7_3D_STATUS_FAULT) != 0u) {
            /* Genuine hard GPU fault (FAULT without IDLE): reset and latch off. */
            if (use_ram)
                st = G7_3D_READ(a, G7_3D_REG_STATUS);
            ULONG err = G7_3D_READ(a, G7_3D_REG_LAST_ERR);
            if ((st & G7_3D_STATUS_FAULT) != 0u && (st & G7_3D_STATUS_IDLE) == 0u) {
                g7_3d_latch_fault_locked(a);
                return err ? (UINT32)err : G7_3D_ERR_GPU_FAULT;
            }
            if (use_ram)
                a->render3d_seq = G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
            return err ? (UINT32)err : G7_3D_ERR_ENCODE;
        }
        if (done == next_seq && (st & G7_3D_STATUS_BUSY) == 0u) {
            a->render3d_seq = next_seq;
            ULONG err = use_ram ? (ULONG)(*ram_err_p) : G7_3D_READ(a, G7_3D_REG_LAST_ERR);
            if (use_ram && err != G7_3D_OK)
                err = G7_3D_READ(a, G7_3D_REG_LAST_ERR);
            if (err == G7_3D_ERR_GPU_FAULT || err == G7_3D_ERR_GPU_TIMEOUT ||
                err == G7_3D_ERR_GPU_SUBMIT) {
                g7_3d_latch_fault_locked(a);
            }
            return (UINT32)err;
        }
        if ((st & G7_3D_STATUS_IDLE) != 0u && (st & G7_3D_STATUS_BUSY) == 0u && done != next_seq) {
            if (use_ram) {
                ULONG bar_done = G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
                if (bar_done == next_seq) {
                    a->render3d_seq = next_seq;
                    return (UINT32)G7_3D_READ(a, G7_3D_REG_LAST_ERR);
                }
                a->render3d_seq = bar_done;
            }
            ULONG err = G7_3D_READ(a, G7_3D_REG_LAST_ERR);
            if (err == G7_3D_ERR_GPU_FAULT || err == G7_3D_ERR_GPU_TIMEOUT ||
                err == G7_3D_ERR_GPU_SUBMIT) {
                g7_3d_latch_fault_locked(a);
            }
            return err ? (UINT32)err : G7_3D_ERR_STATE;
        }
        if ((spin & 255u) == 255u) {
            if (KeQueryInterruptTime() >= deadline)
                break;
            KeStallExecutionProcessor(10);
        }
        g7_3d_pause();
    }

    if (use_ram)
        a->render3d_seq = G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
    g7_3d_latch_fault_locked(a);
    return G7_3D_ERR_GPU_TIMEOUT;
}

static UINT32 g7_3d_sync_slot_locked(ADAPTER *a, G7_3D_HOST_SLOT *s) {
    if (!a->render3d || !s || !s->in_use || !s->maybe_gpu_dirty)
        return G7_3D_OK;
    if (!g7_3d_rt_fmt_is_color(s->rt_fmt)) {
        s->maybe_gpu_dirty = FALSE;
        return G7_3D_OK;
    }

    UINT64 total64 = (UINT64)s->pitch * (UINT64)s->height;
    if (total64 == 0ull || total64 > G7_3D_MAX_RT_BYTES)
        return G7_3D_ERR_BOUNDS;
    UINT32 total_bytes = (UINT32)total64;

    UINT64 dst_gpa = 0ull;
    BOOLEAN need_bounce = FALSE;
    UINT32 fp = 0u, bo = 0u, pc = 0u, ph = 0u;
    BOOLEAN contig = FALSE;

    if (s->seg == 1u) {
        if ((UINT64)s->base + total64 > (UINT64)a->bytes)
            return G7_3D_ERR_BOUNDS;
        dst_gpa = (UINT64)a->base.QuadPart + (UINT64)s->base;
    } else if (s->seg == 2u) {
        if (!g7_3d_aperture_inspect(a, s->base, 0u, total_bytes,
                                    &fp, &bo, &pc, &ph, &contig, &dst_gpa))
            return G7_3D_ERR_GUEST_MEM;
        if (fp != s->first_page || pc != s->page_count || ph != s->pfn_hash)
            return G7_3D_ERR_GUEST_MEM;
        if (!contig) {
            if (!a->render3d_stage || total_bytes > a->render3d_stage_bytes)
                return G7_3D_ERR_BOUNDS;
            dst_gpa = (UINT64)a->render3d_stage_pa.QuadPart;
            need_bounce = TRUE;
        }
    } else {
        return G7_3D_ERR_STATE;
    }

    G7_3D_CMD_HEADER hdr;
    RtlZeroMemory(&hdr, sizeof(hdr));
    hdr.magic = G7_RENDER_3D_MAGIC;
    hdr.version = G7_RENDER_3D_VERSION;
    hdr.flags = 0u;
    hdr.op_count = 1u;
    hdr.total_bytes = (UINT32)(sizeof(G7_3D_CMD_HEADER) + sizeof(G7_3D_CMD_SYNC_READ));

    G7_3D_CMD_SYNC_READ cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.hdr.opcode = G7_3D_OP_SYNC_READ;
    cmd.hdr.size_bytes = (UINT16)sizeof(cmd);
    cmd.surf_id = s->surf_id;
    cmd.pitch = s->pitch;
    cmd.dst_gpa = dst_gpa;
    cmd.w = s->width;
    cmd.h = s->height;
    cmd.fmt = s->rt_fmt;

    PUCHAR ring = (PUCHAR)a->render3d_ring;
    RtlCopyMemory(ring, &hdr, sizeof(hdr));
    RtlCopyMemory(ring + sizeof(hdr), &cmd, sizeof(cmd));

    UINT32 err = g7_3d_ring_kick_locked(a, hdr.total_bytes);
    if (err == G7_3D_OK) {
        if (need_bounce) {
            KeMemoryBarrier();
            g7_3d_aperture_copy_from_linear(a, fp, bo, (const UCHAR *)a->render3d_stage,
                                            total_bytes);
        }
        s->maybe_gpu_dirty = FALSE;
    } else if (err == G7_3D_ERR_RESOURCE_UNKNOWN) {
        s->maybe_gpu_dirty = FALSE;
        err = G7_3D_OK;
    }
    return err;
}

static UINT32 g7_3d_discard_locked(ADAPTER *a, UINT32 res_kind, UINT32 res_id) {
    if (!a->render3d || !a->render3d_ring || res_id == 0u)
        return G7_3D_OK;
    if (res_kind < G7_3D_RES_KIND_RT || res_kind > G7_3D_RES_KIND_DEPTH)
        return G7_3D_ERR_FORMAT;

    G7_3D_CMD_HEADER hdr;
    RtlZeroMemory(&hdr, sizeof(hdr));
    hdr.magic = G7_RENDER_3D_MAGIC;
    hdr.version = G7_RENDER_3D_VERSION;
    hdr.op_count = 1u;
    hdr.total_bytes = (UINT32)(sizeof(G7_3D_CMD_HEADER) + sizeof(G7_3D_CMD_DISCARD_RES));

    G7_3D_CMD_DISCARD_RES cmd;
    RtlZeroMemory(&cmd, sizeof(cmd));
    cmd.hdr.opcode = G7_3D_OP_DISCARD_RES;
    cmd.hdr.size_bytes = (UINT16)sizeof(cmd);
    cmd.res_kind = res_kind;
    cmd.res_id = res_id;

    PUCHAR ring = (PUCHAR)a->render3d_ring;
    RtlCopyMemory(ring, &hdr, sizeof(hdr));
    RtlCopyMemory(ring + sizeof(hdr), &cmd, sizeof(cmd));

    UINT32 err = g7_3d_ring_kick_locked(a, hdr.total_bytes);
    if (err == G7_3D_ERR_RESOURCE_UNKNOWN)
        err = G7_3D_OK;
    return err;
}

static void g7_3d_init_adapter(ADAPTER *a) {
    KeInitializeSpinLock(&a->render3d_lock);
}

static void g7_3d_start(ADAPTER *a) {
    a->render3d = FALSE;
    a->render3d_caps = 0u;
    a->render3d_version = 0u;
    a->render3d_seq = 0u;
    a->render3d_lru = 0ull;
    a->render3d_ring = NULL;
    a->render3d_ring_pa.QuadPart = 0;
    a->render3d_ring_bytes = 0u;
    a->render3d_stage = NULL;
    a->render3d_stage_pa.QuadPart = 0;
    a->render3d_stage_bytes = 0u;
    RtlZeroMemory(a->render3d_slots, sizeof(a->render3d_slots));

    if (!a->irq || !a->regs)
        return;

    /* STRICT READ-ONLY PROBE FIRST: never write +0x640..+0x67C on legacy G7T3 or QEMU! */
    ULONG id3d = G7_3D_READ(a, G7_3D_REG_ID);
    if (id3d != G7_3D_ID)
        return;

    ULONG ver3d = G7_3D_READ(a, G7_3D_REG_VERSION);
    ULONG caps3d = G7_3D_READ(a, G7_3D_REG_CAPS);
    ULONG st3d = G7_3D_READ(a, G7_3D_REG_STATUS);
    if (ver3d != G7_3D_VERSION || (caps3d & G7_3D_CAP_RENDER3D) == 0u ||
        ((st3d & G7_3D_STATUS_FAULT) != 0u && (st3d & G7_3D_STATUS_IDLE) == 0u))
        return;

    PHYSICAL_ADDRESS low = {0};
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary = {0};
    high.QuadPart = 0xFFFFFFFFULL;

    PVOID ring = MmAllocateContiguousMemorySpecifyCache(
        G7_3D_RING_MAX_BYTES, low, high, boundary, MmCached);
    if (!ring)
        return;

    PHYSICAL_ADDRESS ring_pa = MmGetPhysicalAddress(ring);
    if (ring_pa.QuadPart == 0 || (ring_pa.LowPart & (PAGE_SIZE - 1u)) != 0u) {
        MmFreeContiguousMemorySpecifyCache(ring, G7_3D_RING_MAX_BYTES, MmCached);
        return;
    }

    /* Allocate physically contiguous DMA bounce arena for non-contiguous Seg 2 pages. */
    static const UINT32 stage_sizes[5] = {
        32u * 1024u * 1024u,
        16u * 1024u * 1024u,
        8u * 1024u * 1024u,
        4u * 1024u * 1024u,
        2u * 1024u * 1024u
    };
    PVOID stage = NULL;
    PHYSICAL_ADDRESS stage_pa = {0};
    UINT32 stage_bytes = 0u;
    for (UINT i = 0u; i < 5u; ++i) {
        stage = MmAllocateContiguousMemorySpecifyCache(
            stage_sizes[i], low, high, boundary, MmCached);
        if (stage) {
            stage_pa = MmGetPhysicalAddress(stage);
            if (stage_pa.QuadPart != 0 && (stage_pa.LowPart & (PAGE_SIZE - 1u)) == 0u) {
                stage_bytes = stage_sizes[i];
                break;
            }
            MmFreeContiguousMemorySpecifyCache(stage, stage_sizes[i], MmCached);
            stage = NULL;
        }
    }
    if (!stage) {
        MmFreeContiguousMemorySpecifyCache(ring, G7_3D_RING_MAX_BYTES, MmCached);
        return;
    }

    RtlZeroMemory(ring, G7_3D_RING_MAX_BYTES);
    KeMemoryBarrier();
    G7_3D_WRITE(a, G7_3D_REG_RING_GPA_LO, ring_pa.LowPart);
    G7_3D_WRITE(a, G7_3D_REG_RING_GPA_HI, (ULONG)ring_pa.HighPart);
    G7_3D_WRITE(a, G7_3D_REG_RING_BYTES, G7_3D_RING_MAX_BYTES);
    KeMemoryBarrier();

    if (G7_3D_READ(a, G7_3D_REG_RING_GPA_LO) == ring_pa.LowPart &&
        G7_3D_READ(a, G7_3D_REG_RING_GPA_HI) == (ULONG)ring_pa.HighPart) {
        a->render3d_ring = ring;
        a->render3d_ring_pa = ring_pa;
        a->render3d_ring_bytes = G7_3D_RING_MAX_BYTES;
        a->render3d_stage = stage;
        a->render3d_stage_pa = stage_pa;
        a->render3d_stage_bytes = stage_bytes;
        a->render3d_seq = G7_3D_READ(a, G7_3D_REG_COMPLETED_SEQ);
        a->render3d_version = (UINT32)ver3d;
        a->render3d_caps = (UINT32)caps3d;
        a->render3d = TRUE;
    } else {
        G7_3D_WRITE(a, G7_3D_REG_RING_BYTES, 0u);
        G7_3D_WRITE(a, G7_3D_REG_RING_GPA_LO, 0u);
        G7_3D_WRITE(a, G7_3D_REG_RING_GPA_HI, 0u);
        MmFreeContiguousMemorySpecifyCache(stage, stage_bytes, MmCached);
        MmFreeContiguousMemorySpecifyCache(ring, G7_3D_RING_MAX_BYTES, MmCached);
    }
}

static void g7_3d_stop(ADAPTER *a) {
    KIRQL old_irql;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d && a->regs) {
        for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
            if (a->render3d_slots[i].in_use && a->render3d_slots[i].maybe_gpu_dirty && a->render3d)
                (void)g7_3d_sync_slot_locked(a, &a->render3d_slots[i]);
        }
        G7_3D_WRITE(a, G7_3D_REG_RING_BYTES, 0u);
        G7_3D_WRITE(a, G7_3D_REG_RING_GPA_LO, 0u);
        G7_3D_WRITE(a, G7_3D_REG_RING_GPA_HI, 0u);
    }
    a->render3d = FALSE;
    a->render3d_caps = 0u;
    a->render3d_version = 0u;
    RtlZeroMemory(a->render3d_slots, sizeof(a->render3d_slots));
    KeReleaseSpinLock(&a->render3d_lock, old_irql);

    if (a->render3d_stage) {
        MmFreeContiguousMemorySpecifyCache(a->render3d_stage, a->render3d_stage_bytes, MmCached);
        a->render3d_stage = NULL;
        a->render3d_stage_pa.QuadPart = 0;
        a->render3d_stage_bytes = 0u;
    }
    if (a->render3d_ring) {
        MmFreeContiguousMemorySpecifyCache(a->render3d_ring, a->render3d_ring_bytes, MmCached);
        a->render3d_ring = NULL;
        a->render3d_ring_pa.QuadPart = 0;
        a->render3d_ring_bytes = 0u;
    }
}

static NTSTATUS g7_3d_query_adapter_priv(const ADAPTER *a, IN_CONST_PDXGKARG_QUERYADAPTERINFO q) {
    if (!a || !q || !q->pOutputData)
        return STATUS_INVALID_PARAMETER;
    if (q->OutputDataSize < sizeof(G7_ADAPTER_PRIVATE_DATA))
        return STATUS_BUFFER_TOO_SMALL;
    G7_ADAPTER_PRIVATE_DATA priv;
    RtlZeroMemory(&priv, sizeof(priv));
    priv.magic = G7_ADAPTER_PRIV_MAGIC;
    priv.abi_version = G7_ADAPTER_PRIV_VERSION;
    priv.render3d_version = a->render3d ? a->render3d_version : 0u;
    priv.render3d_caps = a->render3d ? a->render3d_caps : 0u;
    priv.accel2d_caps = a->accel2d ? a->accel2d_caps : 0u;
    priv.ring_bytes = a->render3d ? a->render3d_ring_bytes : 0u;
    priv.stage_bytes = a->render3d ? a->render3d_stage_bytes : 0u;
    RtlCopyMemory(q->pOutputData, &priv, sizeof(priv));
    return STATUS_SUCCESS;
}

static UINT32 g7_3d_sync_read(ADAPTER *a, UINT32 surf_id, BOOLEAN *out_did_sync) {
    if (out_did_sync)
        *out_did_sync = FALSE;
    if (!a || !a->render3d)
        return G7_3D_OK;

    KIRQL old_irql;
    UINT32 err = G7_3D_OK;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d) {
        if (surf_id == 0u) {
            for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
                if (a->render3d_slots[i].in_use && a->render3d_slots[i].maybe_gpu_dirty &&
                    a->render3d) {
                    UINT32 se = g7_3d_sync_slot_locked(a, &a->render3d_slots[i]);
                    if (se == G7_3D_OK && out_did_sync)
                        *out_did_sync = TRUE;
                    else if (se != G7_3D_OK && err == G7_3D_OK)
                        err = se;
                }
            }
        } else {
            INT idx = g7_3d_find_slot_locked(a, surf_id);
            if (idx >= 0 && a->render3d_slots[idx].maybe_gpu_dirty) {
                err = g7_3d_sync_slot_locked(a, &a->render3d_slots[idx]);
                if (err == G7_3D_OK && out_did_sync)
                    *out_did_sync = TRUE;
            }
        }
    }
    KeReleaseSpinLock(&a->render3d_lock, old_irql);
    return err;
}

static UINT32 g7_3d_mark_cpu_dirty(ADAPTER *a, UINT32 surf_id) {
    if (!a || !a->render3d || surf_id == 0u)
        return G7_3D_OK;
    KIRQL old_irql;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d) {
        INT idx = g7_3d_find_slot_locked(a, surf_id);
        if (idx >= 0)
            a->render3d_slots[idx].maybe_gpu_dirty = FALSE;
    }
    KeReleaseSpinLock(&a->render3d_lock, old_irql);
    return G7_3D_OK;
}

static void g7_3d_unregister(ADAPTER *a, UINT32 surf_id) {
    if (!a || !a->render3d || surf_id == 0u)
        return;
    KIRQL old_irql;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d) {
        INT idx = g7_3d_find_slot_locked(a, surf_id);
        if (idx >= 0) {
            UINT32 kind = g7_3d_rt_fmt_is_depth(a->render3d_slots[idx].rt_fmt)
                              ? G7_3D_RES_KIND_DEPTH
                              : G7_3D_RES_KIND_RT;
            (void)g7_3d_discard_locked(a, kind, surf_id);
            RtlZeroMemory(&a->render3d_slots[idx], sizeof(a->render3d_slots[idx]));
        }
    }
    KeReleaseSpinLock(&a->render3d_lock, old_irql);
}

static void g7_3d_unmap_aperture_range(ADAPTER *a, UINT32 start_page, UINT32 page_count) {
    if (!a || !a->render3d || page_count == 0u)
        return;
    UINT32 end_page = start_page + page_count;
    KIRQL old_irql;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d) {
        for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
            G7_3D_HOST_SLOT *s = &a->render3d_slots[i];
            if (!s->in_use || s->seg != 2u)
                continue;
            UINT32 s_end = s->first_page + s->page_count;
            if (s->first_page < end_page && start_page < s_end) {
                if (s->maybe_gpu_dirty && a->render3d)
                    (void)g7_3d_sync_slot_locked(a, s);
                if (a->render3d) {
                    UINT32 kind = g7_3d_rt_fmt_is_depth(s->rt_fmt)
                                      ? G7_3D_RES_KIND_DEPTH
                                      : G7_3D_RES_KIND_RT;
                    (void)g7_3d_discard_locked(a, kind, s->surf_id);
                }
                RtlZeroMemory(s, sizeof(*s));
            }
        }
    }
    KeReleaseSpinLock(&a->render3d_lock, old_irql);
}

static void g7_3d_sync_range(ADAPTER *a, UINT32 seg, UINT32 base, UINT32 bytes,
                             BOOLEAN mark_cpu_dirty) {
    if (!a || !a->render3d || bytes == 0u || (seg != 1u && seg != 2u))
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
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d) {
        for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
            G7_3D_HOST_SLOT *s = &a->render3d_slots[i];
            if (!s->in_use || s->seg != seg)
                continue;
            UINT32 s_start = (seg == 1u) ? s->base : s->first_page;
            UINT32 s_end = s_start + ((seg == 1u) ? (s->height * s->pitch) : s->page_count);
            if (s_start < r_end && r_start < s_end) {
                if (mark_cpu_dirty) {
                    s->maybe_gpu_dirty = FALSE;
                } else if (s->maybe_gpu_dirty && a->render3d) {
                    (void)g7_3d_sync_slot_locked(a, s);
                }
            }
        }
    }
    KeReleaseSpinLock(&a->render3d_lock, old_irql);
}

static void g7_3d_reset_from_timeout(ADAPTER *a) {
    if (!a || !a->render3d)
        return;
    KIRQL old_irql;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (a->render3d && a->regs) {
        ULONG st = G7_3D_READ(a, G7_3D_REG_STATUS);
        if (((st & G7_3D_STATUS_FAULT) != 0u && (st & G7_3D_STATUS_IDLE) == 0u) ||
            (st & G7_3D_STATUS_BUSY) != 0u) {
            g7_3d_latch_fault_locked(a);
        } else {
            for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
                if (a->render3d_slots[i].in_use && a->render3d_slots[i].maybe_gpu_dirty &&
                    a->render3d)
                    (void)g7_3d_sync_slot_locked(a, &a->render3d_slots[i]);
            }
        }
    }
    KeReleaseSpinLock(&a->render3d_lock, old_irql);
}

#endif /* G7_KMD_RENDER3D_CORE */

/* ============================================================================
 * Phase 3: WDDM DDI handlers (G7Render, G7Patch, G7SubmitCommand, G7Escape)
 *          Included right after memory.inc where G7_ALLOC is defined.
 * ============================================================================ */
#ifdef G7_KMD_RENDER3D_DDI
#undef G7_KMD_RENDER3D_DDI

static BOOLEAN g7_3d_priv_add_alloc(G7_RENDER3D_PRIV *priv,
                                    const DXGK_ALLOCATIONLIST *alloc_list,
                                    UINT alloc_list_size,
                                    UINT32 alloc_idx,
                                    UINT32 add_flags,
                                    UINT32 *out_local_idx,
                                    UINT32 *out_byte_size) {
    if (alloc_idx >= alloc_list_size)
        return FALSE;
    const DXGK_ALLOCATIONLIST *al = &alloc_list[alloc_idx];
    const G7_ALLOC *rec = (const G7_ALLOC *)al->hDeviceSpecificAllocation;
    if (!rec || rec->magic != G7_ALLOC_MAGIC || rec->surf_id == 0u || rec->surf_id == 0xFFFFFFFFu)
        return FALSE;

    UINT32 bsz = rec->byte_size;
    if (bsz == 0u || bsz > G7_3D_MAX_RT_BYTES)
        return FALSE;

    for (UINT32 k = 0u; k < priv->alloc_count; ++k) {
        if (priv->allocs[k].alloc_idx == alloc_idx) {
            priv->allocs[k].flags |= add_flags;
            *out_local_idx = k;
            *out_byte_size = priv->allocs[k].byte_size;
            return TRUE;
        }
    }
    if (priv->alloc_count >= G7_RENDER_3D_MAX_ALLOCS)
        return FALSE;

    UINT32 idx = priv->alloc_count++;
    G7_R3D_PRIV_ALLOC *pa = &priv->allocs[idx];
    RtlZeroMemory(pa, sizeof(*pa));
    pa->alloc_idx = alloc_idx;
    pa->surf_id = rec->surf_id;
    pa->width = rec->s.width;
    pa->height = rec->s.height;
    pa->pitch = rec->s.pitch;
    pa->byte_size = bsz;
    pa->rt_fmt = g7_3d_rt_fmt_from_d3d(rec->s.format);
    pa->seg = (al->SegmentId == 1u || al->SegmentId == 2u) ? al->SegmentId : 0u;
    pa->base = (pa->seg != 0u && !al->PhysicalAddress.HighPart)
                   ? al->PhysicalAddress.LowPart
                   : MAXULONG;
    pa->flags = add_flags;
    if (rec->s.type == D3DKMDT_STANDARDALLOCATION_GDISURFACE)
        pa->flags |= G7_R3D_ALLOC_FLAG_GDI;
    *out_local_idx = idx;
    *out_byte_size = bsz;
    return TRUE;
}

static BOOLEAN g7_3d_offset_is_legal_gpa(const G7_RENDER3D_PRIV *priv, UINT32 target_off,
                                         BOOLEAN *out_is_color_rt, UINT32 *out_op_off) {
    UINT32 off = 0u;
    *out_is_color_rt = FALSE;
    *out_op_off = 0u;

    for (UINT32 i = 0u; i < priv->op_count; ++i) {
        if (priv->op_bytes - off < sizeof(G7_3D_OP_HDR))
            return FALSE;
        const G7_3D_OP_HDR *oh = (const G7_3D_OP_HDR *)(priv->ops + off);
        UINT32 sz = oh->size_bytes;
        if (sz < sizeof(G7_3D_OP_HDR) || sz > priv->op_bytes - off)
            return FALSE;
        if (target_off >= off && target_off < off + sz) {
            UINT32 rel = target_off - off;
            *out_op_off = off;
            switch (oh->opcode) {
            case G7_3D_OP_BIND_RT:
                if (rel == FIELD_OFFSET(G7_3D_CMD_BIND_RT, color.gpa)) {
                    *out_is_color_rt = TRUE;
                    return TRUE;
                }
                if (rel == FIELD_OFFSET(G7_3D_CMD_BIND_RT, depth.gpa))
                    return TRUE;
                return FALSE;
            case G7_3D_OP_UPLOAD_BUF:
                return (rel == FIELD_OFFSET(G7_3D_CMD_UPLOAD_BUF, gpa)) ? TRUE : FALSE;
            case G7_3D_OP_UPLOAD_TEX:
                return (rel == FIELD_OFFSET(G7_3D_CMD_UPLOAD_TEX, gpa)) ? TRUE : FALSE;
            case G7_3D_OP_SET_SHADER:
                return (rel == FIELD_OFFSET(G7_3D_CMD_SET_SHADER, vs_bc_gpa) ||
                        rel == FIELD_OFFSET(G7_3D_CMD_SET_SHADER, ps_bc_gpa) ||
                        rel == FIELD_OFFSET(G7_3D_CMD_SET_SHADER, vs_const_gpa) ||
                        rel == FIELD_OFFSET(G7_3D_CMD_SET_SHADER, ps_const_gpa))
                           ? TRUE
                           : FALSE;
            case G7_3D_OP_SYNC_READ:
                if (rel == FIELD_OFFSET(G7_3D_CMD_SYNC_READ, dst_gpa)) {
                    *out_is_color_rt = TRUE;
                    return TRUE;
                }
                return FALSE;
            default:
                return FALSE;
            }
        }
        off += sz;
    }
    return FALSE;
}

static NTSTATUS g7_3d_render_validate(ADAPTER *a, INOUT_PDXGKARG_RENDER q) {
    if (!a->render3d)
        return STATUS_DEVICE_NOT_READY;
    if (q->CommandLength < sizeof(G7_RENDER_3D_UMD_HDR) + sizeof(G7_3D_OP_HDR) ||
        q->CommandLength > sizeof(G7_RENDER_3D_UMD_HDR) + G7_RENDER_3D_MAX_OP_BYTES +
                               G7_RENDER_3D_MAX_RELOCS * sizeof(G7_RENDER_3D_RELOC))
        return STATUS_INVALID_USER_BUFFER;

    G7_RENDER3D_PRIV *priv = (G7_RENDER3D_PRIV *)q->pDmaBufferPrivateData;
    G7_RENDER_3D_UMD_HDR hdr = {0};
    NTSTATUS status = STATUS_SUCCESS;

    __try {
        ProbeForRead((PVOID)q->pCommand, q->CommandLength, 4);
        RtlCopyMemory(&hdr, q->pCommand, sizeof(hdr));
        if (hdr.magic != G7_RENDER_3D_MAGIC || hdr.version != G7_RENDER_3D_VERSION ||
            (hdr.batch_flags & ~G7_3D_BATCH_FLAGS_VALID) != 0u ||
            hdr.op_count < 1u || hdr.op_count > G7_3D_MAX_OPS_PER_BATCH ||
            hdr.op_bytes < sizeof(G7_3D_OP_HDR) || (hdr.op_bytes & 7u) != 0u ||
            hdr.op_bytes > G7_RENDER_3D_MAX_OP_BYTES ||
            hdr.reloc_count > G7_RENDER_3D_MAX_RELOCS ||
            hdr.reserved[0] != 0u || hdr.reserved[1] != 0u) {
            status = STATUS_INVALID_USER_BUFFER;
            __leave;
        }
        SIZE_T reloc_bytes = (SIZE_T)hdr.reloc_count * sizeof(G7_RENDER_3D_RELOC);
        if ((SIZE_T)q->CommandLength != sizeof(G7_RENDER_3D_UMD_HDR) + (SIZE_T)hdr.op_bytes + reloc_bytes) {
            status = STATUS_INVALID_USER_BUFFER;
            __leave;
        }
        /* Single copy into kernel memory prevents any TOCTOU double-fetch. */
        const UCHAR *src_base = (const UCHAR *)q->pCommand + sizeof(G7_RENDER_3D_UMD_HDR);
        RtlCopyMemory(priv->ops, src_base, hdr.op_bytes);
        if (reloc_bytes > 0u)
            RtlCopyMemory(priv->relocs, src_base + hdr.op_bytes, reloc_bytes);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
    }
    if (!NT_SUCCESS(status))
        return status;

    priv->magic = G7_PRIV_MAGIC_RENDER3D;
    priv->batch_flags = hdr.batch_flags;
    priv->alloc_count = 0u;
    priv->op_count = hdr.op_count;
    priv->op_bytes = hdr.op_bytes;
    priv->reloc_count = hdr.reloc_count;

    /* Pass 1: validate packed op framing strictly in kernel memory. */
    UINT32 off = 0u;
    UINT32 draws = 0u;
    for (UINT32 i = 0u; i < priv->op_count; ++i) {
        if (priv->op_bytes - off < sizeof(G7_3D_OP_HDR))
            return STATUS_INVALID_USER_BUFFER;
        const G7_3D_OP_HDR *oh = (const G7_3D_OP_HDR *)(priv->ops + off);
        UINT32 expect_sz = g7_3d_expected_op_size(oh->opcode);
        if (expect_sz == 0u || (UINT32)oh->size_bytes != expect_sz ||
            expect_sz > priv->op_bytes - off)
            return STATUS_INVALID_USER_BUFFER;
        if (oh->opcode == G7_3D_OP_DRAW) {
            if (g7_3d_validate_draw((const G7_3D_CMD_DRAW *)(priv->ops + off)) != G7_3D_OK)
                return STATUS_INVALID_USER_BUFFER;
            draws++;
            if (draws > G7_3D_MAX_DRAWS_PER_PASS)
                return STATUS_INVALID_USER_BUFFER;
        } else if (oh->opcode == G7_3D_OP_CLEAR) {
            if (g7_3d_validate_clear((const G7_3D_CMD_CLEAR *)(priv->ops + off)) != G7_3D_OK)
                return STATUS_INVALID_USER_BUFFER;
        } else if (oh->opcode == G7_3D_OP_SET_STATE) {
            if (g7_3d_validate_set_state((const G7_3D_CMD_SET_STATE *)(priv->ops + off)) != G7_3D_OK)
                return STATUS_INVALID_USER_BUFFER;
        } else if (oh->opcode == G7_3D_OP_DISCARD_RES) {
            if (g7_3d_validate_discard_res((const G7_3D_CMD_DISCARD_RES *)(priv->ops + off)) != G7_3D_OK)
                return STATUS_INVALID_USER_BUFFER;
        }
        off += expect_sz;
    }
    if (off != priv->op_bytes)
        return STATUS_INVALID_USER_BUFFER;

    /* Pass 2: validate every relocation against exact legal GPA field offsets and KM allocations. */
    for (UINT32 r = 0u; r < priv->reloc_count; ++r) {
        G7_RENDER_3D_RELOC *rl = &priv->relocs[r];
        if ((rl->flags & ~G7_R3D_RELOC_FLAGS_VALID) != 0u || rl->reserved != 0u ||
            rl->byte_size == 0u || rl->byte_size > G7_3D_MAX_RT_BYTES)
            return STATUS_INVALID_USER_BUFFER;

        BOOLEAN is_color_rt = FALSE;
        UINT32 op_off = 0u;
        if (!g7_3d_offset_is_legal_gpa(priv, rl->op_gpa_offset, &is_color_rt, &op_off))
            return STATUS_INVALID_USER_BUFFER;

        UINT32 add_flags = 0u;
        if ((rl->flags & G7_R3D_RELOC_FLAG_WRITE) != 0u)
            add_flags |= G7_R3D_ALLOC_FLAG_WRITE;
        if (is_color_rt)
            add_flags |= G7_R3D_ALLOC_FLAG_COLOR_RT;

        UINT32 local_idx = 0u;
        UINT32 alloc_bsz = 0u;
        if (!g7_3d_priv_add_alloc(priv, q->pAllocationList, q->AllocationListSize,
                                  rl->alloc_idx, add_flags, &local_idx, &alloc_bsz))
            return STATUS_INVALID_PARAMETER;

        if (rl->alloc_offset > alloc_bsz || rl->byte_size > alloc_bsz - rl->alloc_offset)
            return STATUS_INVALID_PARAMETER;

        /* Canonicalize color RT / SYNC_READ surf_id to KMD's G7_ALLOC.surf_id. */
        if (is_color_rt) {
            G7_3D_OP_HDR *oh = (G7_3D_OP_HDR *)(priv->ops + op_off);
            if (oh->opcode == G7_3D_OP_BIND_RT) {
                G7_3D_CMD_BIND_RT *brt = (G7_3D_CMD_BIND_RT *)oh;
                brt->color.surf_id = priv->allocs[local_idx].surf_id;
            } else if (oh->opcode == G7_3D_OP_SYNC_READ) {
                G7_3D_CMD_SYNC_READ *sr = (G7_3D_CMD_SYNC_READ *)oh;
                sr->surf_id = priv->allocs[local_idx].surf_id;
            }
        }
        rl->alloc_idx = local_idx;
    }

    /* Emit VidMm patch locations so every referenced allocation is guaranteed resident. */
    UINT dma_words = priv->alloc_count ? priv->alloc_count : 2u;
    UINT dma_bytes = (dma_words * 4u + 7u) & ~7u;
    if (dma_bytes < 8u)
        dma_bytes = 8u;
    if (q->PatchLocationListOutSize < priv->alloc_count || q->DmaSize < dma_bytes)
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;

    ULONG *words = (ULONG *)q->pDmaBuffer;
    RtlZeroMemory(words, dma_bytes);
    for (UINT32 k = 0u; k < priv->alloc_count; ++k) {
        words[k] = priv->allocs[k].base;
        *q->pPatchLocationListOut++ = (D3DDDI_PATCHLOCATIONLIST){
            .AllocationIndex = priv->allocs[k].alloc_idx,
            .SlotId = k,
            .PatchOffset = k * 4u,
        };
    }

    q->pDmaBuffer = (PUCHAR)q->pDmaBuffer + dma_bytes;
    q->pDmaBufferPrivateData = (PUCHAR)q->pDmaBufferPrivateData + G7_DMA_PRIV_BYTES;
    return STATUS_SUCCESS;
}

static NTSTATUS g7_3d_patch(IN_CONST_PDXGKARG_PATCH p, PUCHAR priv_ptr, PUCHAR dma_ptr) {
    UINT priv_off = p->DmaBufferPrivateDataSubmissionStartOffset;
    UINT dma_off = p->DmaBufferSubmissionStartOffset;
    if (p->DmaBufferPrivateDataSize - priv_off < sizeof(G7_RENDER3D_PRIV))
        return STATUS_INVALID_PARAMETER;
    G7_RENDER3D_PRIV *priv = (G7_RENDER3D_PRIV *)priv_ptr;
    if (priv->alloc_count > G7_RENDER_3D_MAX_ALLOCS)
        return STATUS_INVALID_PARAMETER;
    if (priv->alloc_count > 0u && p->DmaBufferSize - dma_off < priv->alloc_count * 4u)
        return STATUS_INVALID_PARAMETER;

    ULONG *words = (ULONG *)dma_ptr;
    for (UINT32 k = 0u; k < priv->alloc_count; ++k) {
        UINT idx = priv->allocs[k].alloc_idx;
        if (idx >= p->AllocationListSize)
            return STATUS_INVALID_HANDLE;
        const DXGK_ALLOCATIONLIST *al = p->pAllocationList + idx;
        if (al->PhysicalAddress.HighPart || (al->SegmentId != 1u && al->SegmentId != 2u))
            return STATUS_INVALID_PARAMETER;
        priv->allocs[k].seg = al->SegmentId;
        priv->allocs[k].base = al->PhysicalAddress.LowPart;
        words[k] = al->PhysicalAddress.LowPart;
    }
    return STATUS_SUCCESS;
}

static BOOLEAN g7_3d_submit(ADAPTER *a, const G7_RENDER3D_PRIV *priv) {
    if (!a || !a->render3d || !priv || !a->render3d_ring || !a->regs ||
        priv->op_count == 0u || priv->op_bytes == 0u ||
        priv->op_bytes > G7_RENDER_3D_MAX_OP_BYTES ||
        priv->alloc_count > G7_RENDER_3D_MAX_ALLOCS ||
        priv->reloc_count > G7_RENDER_3D_MAX_RELOCS)
        return FALSE;

    /* Cross-engine coherency BEFORE acquiring render3d_lock (never nest spinlocks!). */
    if (a->accel2d && (a->render3d_caps & G7_3D_CAP_SHARED_VM_WITH_2D) == 0u) {
        for (UINT32 k = 0u; k < priv->alloc_count; ++k) {
            if (priv->allocs[k].surf_id != 0u)
                (void)g7_2d_sync_read(a, priv->allocs[k].surf_id);
        }
    }

    KIRQL old_irql;
    KeAcquireSpinLock(&a->render3d_lock, &old_irql);
    if (!a->render3d || !a->render3d_ring || !a->regs) {
        KeReleaseSpinLock(&a->render3d_lock, old_irql);
        return FALSE;
    }

    UINT32 total_bytes = (UINT32)(sizeof(G7_3D_CMD_HEADER) + priv->op_bytes);
    if (total_bytes > a->render3d_ring_bytes) {
        KeReleaseSpinLock(&a->render3d_lock, old_irql);
        return FALSE;
    }

    PUCHAR ring = (PUCHAR)a->render3d_ring;
    PUCHAR ring_ops = ring + sizeof(G7_3D_CMD_HEADER);
    RtlCopyMemory(ring_ops, priv->ops, priv->op_bytes);

    UINT32 stage_cursor = 0u;
    UINT32 wb_count = 0u;
    UINT32 batch_flags = priv->batch_flags;
    BOOLEAN ok = TRUE;

    for (UINT32 r = 0u; r < priv->reloc_count; ++r) {
        const G7_RENDER_3D_RELOC *rl = &priv->relocs[r];
        if (rl->alloc_idx >= priv->alloc_count ||
            rl->op_gpa_offset > priv->op_bytes - sizeof(UINT64)) {
            ok = FALSE;
            break;
        }
        const G7_R3D_PRIV_ALLOC *pa = &priv->allocs[rl->alloc_idx];
        UINT64 resolved_gpa = 0ull;

        if (pa->seg == 1u) {
            if ((UINT64)pa->base + (UINT64)rl->alloc_offset + (UINT64)rl->byte_size >
                (UINT64)a->bytes) {
                ok = FALSE;
                break;
            }
            resolved_gpa = (UINT64)a->base.QuadPart + (UINT64)pa->base + (UINT64)rl->alloc_offset;
            if ((pa->flags & G7_R3D_ALLOC_FLAG_COLOR_RT) != 0u &&
                (pa->flags & G7_R3D_ALLOC_FLAG_WRITE) != 0u) {
                batch_flags |= G7_3D_BATCH_FLAG_SYNC_RT_AFTER;
            }
        } else if (pa->seg == 2u) {
            UINT32 fp = 0u, bo = 0u, pc = 0u, ph = 0u;
            BOOLEAN contig = FALSE;
            if (!g7_3d_aperture_inspect(a, pa->base, rl->alloc_offset, rl->byte_size,
                                        &fp, &bo, &pc, &ph, &contig, &resolved_gpa)) {
                ok = FALSE;
                break;
            }
            if ((pa->flags & G7_R3D_ALLOC_FLAG_GDI) != 0u &&
                (pa->flags & G7_R3D_ALLOC_FLAG_COLOR_RT) != 0u &&
                (pa->flags & G7_R3D_ALLOC_FLAG_WRITE) != 0u) {
                batch_flags |= G7_3D_BATCH_FLAG_SYNC_RT_AFTER;
            }
            BOOLEAN need_read = ((rl->flags & G7_R3D_RELOC_FLAG_READ) != 0u ||
                                 ((pa->flags & G7_R3D_ALLOC_FLAG_GDI) != 0u &&
                                  (pa->flags & G7_R3D_ALLOC_FLAG_COLOR_RT) != 0u))
                                    ? TRUE
                                    : FALSE;
            BOOLEAN need_wb = ((rl->flags & G7_R3D_RELOC_FLAG_WRITEBACK) != 0u ||
                               ((pa->flags & G7_R3D_ALLOC_FLAG_COLOR_RT) != 0u &&
                                (pa->flags & G7_R3D_ALLOC_FLAG_WRITE) != 0u &&
                                (batch_flags & G7_3D_BATCH_FLAG_SYNC_RT_AFTER) != 0u))
                                  ? TRUE
                                  : FALSE;
            if (!need_read && !need_wb) {
                /* GPU-resident color/depth RT: no guest bounce needed until SYNC_READ. */
                resolved_gpa = 0ull;
            } else if (!contig) {
                UINT32 aligned_sz = (rl->byte_size + 15u) & ~15u;
                if (!a->render3d_stage || aligned_sz > a->render3d_stage_bytes ||
                    stage_cursor > a->render3d_stage_bytes - aligned_sz) {
                    ok = FALSE;
                    break;
                }
                UINT32 soff = stage_cursor;
                stage_cursor += aligned_sz;
                if (need_read) {
                    g7_3d_aperture_copy_to_linear(a, fp, bo,
                                                  (PUCHAR)a->render3d_stage + soff,
                                                  rl->byte_size);
                }
                if (need_wb) {
                    if (wb_count >= G7_3D_MAX_WRITEBACKS) {
                        ok = FALSE;
                        break;
                    }
                    a->render3d_wb[wb_count].first_page = fp;
                    a->render3d_wb[wb_count].byte_off = bo;
                    a->render3d_wb[wb_count].byte_size = rl->byte_size;
                    a->render3d_wb[wb_count].stage_off = soff;
                    wb_count++;
                }
                resolved_gpa = (UINT64)a->render3d_stage_pa.QuadPart + (UINT64)soff;
            }
        } else {
            ok = FALSE;
            break;
        }

        RtlCopyMemory(ring_ops + rl->op_gpa_offset, &resolved_gpa, sizeof(UINT64));
    }

    if (ok) {
        G7_3D_CMD_HEADER hdr;
        RtlZeroMemory(&hdr, sizeof(hdr));
        hdr.magic = G7_RENDER_3D_MAGIC;
        hdr.version = G7_RENDER_3D_VERSION;
        hdr.flags = batch_flags;
        hdr.op_count = priv->op_count;
        hdr.total_bytes = total_bytes;
        RtlCopyMemory(ring, &hdr, sizeof(hdr));

        UINT32 err = g7_3d_ring_kick_locked(a, total_bytes);
        if (err != G7_3D_OK) {
            ok = FALSE;
        } else {
            if (wb_count > 0u) {
                KeMemoryBarrier();
                for (UINT32 w = 0u; w < wb_count; ++w) {
                    const G7_3D_WB_ENTRY *wb = &a->render3d_wb[w];
                    g7_3d_aperture_copy_from_linear(
                        a, wb->first_page, wb->byte_off,
                        (const UCHAR *)a->render3d_stage + wb->stage_off,
                        wb->byte_size);
                }
            }

            /* Update KMD host surface slots for written color RTs. */
            BOOLEAN synced_after = ((batch_flags & G7_3D_BATCH_FLAG_SYNC_RT_AFTER) != 0u)
                                       ? TRUE
                                       : FALSE;
            for (UINT32 k = 0u; k < priv->alloc_count; ++k) {
                const G7_R3D_PRIV_ALLOC *pa = &priv->allocs[k];
                if ((pa->flags & G7_R3D_ALLOC_FLAG_COLOR_RT) == 0u ||
                    (pa->flags & G7_R3D_ALLOC_FLAG_WRITE) == 0u ||
                    pa->surf_id == 0u)
                    continue;
                INT hslot = g7_3d_find_slot_locked(a, pa->surf_id);
                if (hslot < 0) {
                    for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
                        if (!a->render3d_slots[i].in_use) {
                            hslot = (INT)i;
                            break;
                        }
                    }
                    if (hslot < 0) {
                        /* LRU eviction of oldest clean/syncable slot. */
                        UINT64 best = ~(UINT64)0;
                        for (UINT i = 0u; i < G7_3D_MAX_SLOTS; ++i) {
                            if (a->render3d_slots[i].last_use < best) {
                                best = a->render3d_slots[i].last_use;
                                hslot = (INT)i;
                            }
                        }
                        if (hslot >= 0 && a->render3d_slots[hslot].maybe_gpu_dirty && a->render3d)
                            (void)g7_3d_sync_slot_locked(a, &a->render3d_slots[hslot]);
                    }
                }
                if (hslot >= 0) {
                    G7_3D_HOST_SLOT *hs = &a->render3d_slots[hslot];
                    RtlZeroMemory(hs, sizeof(*hs));
                    hs->in_use = TRUE;
                    hs->is_gdi = ((pa->flags & G7_R3D_ALLOC_FLAG_GDI) != 0u) ? TRUE : FALSE;
                    hs->surf_id = pa->surf_id;
                    hs->seg = pa->seg;
                    hs->base = pa->base;
                    hs->width = pa->width;
                    hs->height = pa->height;
                    hs->pitch = pa->pitch;
                    hs->rt_fmt = pa->rt_fmt;
                    if (pa->seg == 2u) {
                        UINT64 dummy_gpa = 0ull;
                        BOOLEAN dummy_c = FALSE;
                        (void)g7_3d_aperture_inspect(a, pa->base, 0u, pa->byte_size,
                                                     &hs->first_page, &hs->byte_off,
                                                     &hs->page_count, &hs->pfn_hash,
                                                     &dummy_c, &dummy_gpa);
                    }
                    hs->last_use = ++a->render3d_lru;
                    hs->maybe_gpu_dirty = (pa->seg == 1u || hs->is_gdi || synced_after)
                                              ? FALSE
                                              : TRUE;
                }
            }
        }
    }

    KeReleaseSpinLock(&a->render3d_lock, old_irql);

    /* If we synced directly back to guest RAM/VRAM, inform Accel2D that guest RAM changed. */
    if (ok && a->accel2d && (a->render3d_caps & G7_3D_CAP_SHARED_VM_WITH_2D) == 0u &&
        (batch_flags & G7_3D_BATCH_FLAG_SYNC_RT_AFTER) != 0u) {
        for (UINT32 k = 0u; k < priv->alloc_count; ++k) {
            if ((priv->allocs[k].flags & G7_R3D_ALLOC_FLAG_WRITE) != 0u &&
                priv->allocs[k].surf_id != 0u) {
                (void)g7_2d_mark_cpu_dirty(a, priv->allocs[k].surf_id);
            }
        }
    }
    return ok;
}

static NTSTATUS g7_3d_escape(ADAPTER *a, IN_CONST_PDXGKARG_ESCAPE e) {
    G7_3D_SYNC_ESCAPE esc;
    RtlCopyMemory(&esc, e->pPrivateDriverData, sizeof(esc));
    if (esc.magic != G7_3D_SYNC_MAGIC)
        return STATUS_INVALID_PARAMETER;

    UINT32 err = G7_3D_OK;
    UINT32 arg_out = 0u;
    switch (esc.op) {
    case G7_3D_ESC_QUERY_CAPS:
        break;
    case G7_3D_ESC_SYNC_READ:
        if (a->render3d) {
            if (esc.hAllocation == 0u) {
                err = g7_3d_sync_read(a, 0u, NULL);
            } else {
                DXGKARGCB_GETHANDLEDATA get = {0};
                get.hObject = esc.hAllocation;
                get.Type = DXGK_HANDLE_ALLOCATION;
                const G7_ALLOC *al = (const G7_ALLOC *)a->k.DxgkCbGetHandleData(&get);
                if (!al || al->magic != G7_ALLOC_MAGIC)
                    return STATUS_INVALID_HANDLE;
                err = g7_3d_sync_read(a, al->surf_id, NULL);
            }
        }
        break;
    case G7_3D_ESC_MARK_CPU_DIRTY:
        if (a->render3d) {
            if (esc.hAllocation == 0u)
                return STATUS_INVALID_PARAMETER;
            DXGKARGCB_GETHANDLEDATA get = {0};
            get.hObject = esc.hAllocation;
            get.Type = DXGK_HANDLE_ALLOCATION;
            const G7_ALLOC *al = (const G7_ALLOC *)a->k.DxgkCbGetHandleData(&get);
            if (!al || al->magic != G7_ALLOC_MAGIC)
                return STATUS_INVALID_HANDLE;
            err = g7_3d_mark_cpu_dirty(a, al->surf_id);
        }
        break;
    case G7_3D_ESC_DISCARD_RES:
        if (a->render3d && esc.res_id != 0u) {
            KIRQL old_irql;
            KeAcquireSpinLock(&a->render3d_lock, &old_irql);
            if (a->render3d)
                err = g7_3d_discard_locked(a, esc.res_kind, esc.res_id);
            KeReleaseSpinLock(&a->render3d_lock, old_irql);
        }
        break;
    case G7_3D_ESC_STATS:
        if (a->render3d && a->regs)
            arg_out = (UINT32)G7_3D_READ(a, G7_3D_REG_DRAW_COUNT);
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    esc.caps_out = a->render3d ? a->render3d_caps : 0u;
    esc.status_out = err;
    esc.arg_out = arg_out;
    RtlCopyMemory(e->pPrivateDriverData, &esc, sizeof(esc));
    return STATUS_SUCCESS;
}

#endif /* G7_KMD_RENDER3D_DDI */
