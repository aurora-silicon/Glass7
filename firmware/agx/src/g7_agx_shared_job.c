/* SPDX-License-Identifier: MIT */
/*
 * Freestanding ARM64 shared single-context G15C job coordinator for Glass7
 * combined desktop presentation + native triangle rendering on J516c (T6031).
 */

#include "g7_agx_shared_job.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "agxw_boot_common.h"
#include "agxw_g15_boot.h"
#include "agxw_g15_job.h"

#if defined(_M_ARM64)
extern void g7_agx_log(const char *name, uint64_t a, uint64_t b, uint64_t c);
#define G7S_ERR_LOG(name, a, b, c) \
    g7_agx_log((name), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c))
#else
#define G7S_ERR_LOG(name, a, b, c) \
    do {                           \
        (void)(name);              \
        (void)(a);                 \
        (void)(b);                 \
        (void)(c);                 \
    } while (0)
#endif

#define G7S_CTX_MIN     5u
#define G7S_CTX_MAX     62u
#define G7S_PAGE_SIZE   UINT64_C(0x4000)
#define G7S_PHYS_LIMIT  (UINT64_C(1) << 42)
#define G7S_TTB_VALID   UINT64_C(1)

static int role_index(uint32_t role)
{
    if (role == G7_AGX_SHARED_ROLE_PRESENT)
        return 0;
    if (role == G7_AGX_SHARED_ROLE_RENDER)
        return 1;
    return -1;
}

static int shared_fail(struct g7_agx_shared_job *shared, int err, int32_t upstream)
{
    if (shared != NULL) {
        shared->last_error = err;
        shared->last_upstream_status = upstream;
    }
    return err;
}

static int ranges_overlap_u64(uint64_t a_base, uint64_t a_size,
                              uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0u || b_size == 0u)
        return 0;
    if (a_base > UINT64_MAX - a_size || b_base > UINT64_MAX - b_size)
        return 1;
    return (a_base < b_base + b_size) && (b_base < a_base + a_size);
}

static int span_valid(const struct g7_agx_shared_span *sp)
{
    if (sp == NULL || sp->pa == 0u || sp->size == 0u)
        return 0;
    if (((sp->pa | sp->size) & (G7S_PAGE_SIZE - 1u)) != 0u)
        return 0;
    if (sp->pa >= G7S_PHYS_LIMIT || sp->size > G7S_PHYS_LIMIT - sp->pa)
        return 0;
    if (sp->cpu != 0u) {
        if (sp->size > (uint64_t)SIZE_MAX)
            return 0;
        if (sp->cpu > UINTPTR_MAX - (uintptr_t)sp->size)
            return 0;
    }
    return 1;
}

static int boot_live(const struct agxw_g17_boot *boot)
{
    if (boot == NULL)
        return 0;
    if (!boot->running || boot->faulted || boot->powered_off || boot->g15 == NULL)
        return 0;
    if (boot->config.is_g15c != 1u)
        return 0;
    if (boot->config.chip_id != 0u && boot->config.chip_id != UINT32_C(0x6031))
        return 0;
    if (boot->ops.barrier == NULL || boot->ops.tlbi_all == NULL ||
        boot->ops.tlbi_asid == NULL || boot->ops.clean_poc == NULL)
        return 0;
    return 1;
}

static int ttbr_matches_ctx(uint64_t ttb, uint32_t ctx)
{
    if ((ttb & G7S_TTB_VALID) == 0u)
        return 0;
    if ((uint32_t)(ttb >> 48) != ctx)
        return 0;
    if ((ttb & UINT64_C(0x0000ffffffffc000)) == 0u)
        return 0;
    return 1;
}

static int check_active_ttbat(const struct g7_agx_shared_job *shared,
                              const struct g7_agx_shared_vm *active,
                              uint64_t observed[2])
{
    observed[0] = 0u;
    observed[1] = 0u;
    if (agxw_g17_boot_read_context(shared->boot, shared->context, observed) != 0)
        return 0;
    if (observed[0] != active->ttb0 || observed[1] != active->ttb1)
        return 0;
    if (shared->job.vm != active->mapper ||
        shared->job.vm_ttb[0] != active->ttb0 ||
        shared->job.vm_ttb[1] != active->ttb1)
        return 0;
    return 1;
}

void g7_agx_shared_job_init(struct g7_agx_shared_job *shared)
{
    if (shared == NULL)
        return;
    memset(shared, 0, sizeof(*shared));
}

int g7_agx_shared_job_check_disjoint(const struct g7_agx_shared_job *shared,
                                     const struct g7_agx_shared_span *spans,
                                     uint32_t count)
{
    uint32_t i, j;

    if (shared == NULL || (count != 0u && spans == NULL))
        return G7_AGX_SHARED_ERR_ARGUMENT;
    if (shared->span_count > G7_AGX_SHARED_MAX_SPANS ||
        count > G7_AGX_SHARED_MAX_SPANS - shared->span_count)
        return G7_AGX_SHARED_ERR_OVERLAP;

    for (i = 0u; i < count; ++i) {
        if (!span_valid(&spans[i]))
            return G7_AGX_SHARED_ERR_ARGUMENT;
        for (j = i + 1u; j < count; ++j) {
            if (ranges_overlap_u64(spans[i].pa, spans[i].size,
                                   spans[j].pa, spans[j].size))
                return G7_AGX_SHARED_ERR_OVERLAP;
            if (spans[i].cpu != 0u && spans[j].cpu != 0u &&
                ranges_overlap_u64((uint64_t)spans[i].cpu, spans[i].size,
                                   (uint64_t)spans[j].cpu, spans[j].size))
                return G7_AGX_SHARED_ERR_OVERLAP;
        }
        for (j = 0u; j < shared->span_count; ++j) {
            if (ranges_overlap_u64(spans[i].pa, spans[i].size,
                                   shared->spans[j].pa, shared->spans[j].size))
                return G7_AGX_SHARED_ERR_OVERLAP;
            if (spans[i].cpu != 0u && shared->spans[j].cpu != 0u &&
                ranges_overlap_u64((uint64_t)spans[i].cpu, spans[i].size,
                                   (uint64_t)shared->spans[j].cpu, shared->spans[j].size))
                return G7_AGX_SHARED_ERR_OVERLAP;
        }
    }
    return G7_AGX_SHARED_OK;
}

static void record_spans(struct g7_agx_shared_job *shared,
                         const struct g7_agx_shared_span *spans,
                         uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
        shared->spans[shared->span_count++] = spans[i];
}

void g7_agx_shared_job_fault(struct g7_agx_shared_job *shared,
                             int32_t upstream,
                             int job_stop_status,
                             uint64_t detail,
                             int capture_snapshot)
{
    if (shared == NULL)
        return;
    if (capture_snapshot && shared->boot != NULL && shared->boot->g15 != NULL &&
        !shared->boot->powered_off) {
        agxw_g15_boot_clear_fault_capture(shared->boot);
        agxw_g15_boot_capture_fault_snapshot(shared->boot);
    }
    if (shared->job.published && !shared->job.faulted)
        agxw_g15_job_fail_stop(&shared->job, job_stop_status, detail);
    shared->faulted = 1u;
    shared->busy = 0u;
    shared->last_error = G7_AGX_SHARED_ERR_FAULT;
    shared->last_upstream_status = upstream;
}

int g7_agx_shared_job_register_open(struct g7_agx_shared_job *shared,
                                    struct agxw_g17_boot *boot,
                                    uint32_t role,
                                    uint32_t context,
                                    struct agxw_kernel_uat_mapper *mapper,
                                    uint64_t ttb0,
                                    uint64_t ttb1,
                                    const struct g7_agx_shared_span *spans,
                                    uint32_t span_count)
{
    int idx = role_index(role);
    uint64_t cur[2] = {0u, 0u};
    int st;

    if (shared == NULL || boot == NULL || mapper == NULL || idx < 0 ||
        context < G7S_CTX_MIN || context > G7S_CTX_MAX)
        return shared_fail(shared, G7_AGX_SHARED_ERR_ARGUMENT, 0);
    if (shared->opened || shared->closed || shared->faulted || shared->busy)
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    if (!boot_live(boot))
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    if (!ttbr_matches_ctx(ttb0, context) || !ttbr_matches_ctx(ttb1, context) ||
        ttb0 == ttb1)
        return shared_fail(shared, G7_AGX_SHARED_ERR_ARGUMENT, 0);

    if (!shared->job.published || shared->job.faulted ||
        !shared->job.common_ready || !shared->job.graphics_ready ||
        !shared->job.compute_owner || !shared->job.compute_installed ||
        shared->job.context != context ||
        shared->job.vm != mapper ||
        shared->job.vm_ttb[0] != ttb0 || shared->job.vm_ttb[1] != ttb1 ||
        boot->job_contexts != (UINT64_C(1) << context) ||
        !agxw_g15_job_retirement_proven(&shared->job)) {
        G7S_ERR_LOG("g7s_open_state", context, boot->job_contexts,
                    (uint64_t)shared->job.graphics_ready |
                    ((uint64_t)shared->job.compute_installed << 1));
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, context, 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (agxw_g17_boot_read_context(boot, context, cur) != 0 ||
        cur[0] != ttb0 || cur[1] != ttb1) {
        G7S_ERR_LOG("g7s_open_ttbat", context, cur[0], cur[1]);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, cur[0], 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    st = g7_agx_shared_job_check_disjoint(shared, spans, span_count);
    if (st != G7_AGX_SHARED_OK)
        return shared_fail(shared, st, 0);

    record_spans(shared, spans, span_count);
    shared->boot = boot;
    shared->context = context;
    shared->active_role = role;
    shared->opened = 1u;
    shared->vms[idx].role = role;
    shared->vms[idx].context = context;
    shared->vms[idx].ttb0 = ttb0;
    shared->vms[idx].ttb1 = ttb1;
    shared->vms[idx].mapper = mapper;
    shared->vms[idx].bound = 1u;
    shared->last_error = G7_AGX_SHARED_OK;
    shared->last_upstream_status = 0;
    return G7_AGX_SHARED_OK;
}

int g7_agx_shared_job_attach_vm(struct g7_agx_shared_job *shared,
                                struct agxw_g17_boot *boot,
                                uint32_t role,
                                struct agxw_kernel_uat_mapper *mapper,
                                uint64_t ttb0,
                                uint64_t ttb1,
                                const struct g7_agx_shared_span *spans,
                                uint32_t span_count)
{
    int idx = role_index(role);
    int cur_idx;
    struct g7_agx_shared_vm *active;
    struct agxw_g17_job_vm jvm;
    uint64_t cur_ttbat[2] = {0u, 0u};
    int st;

    if (shared == NULL || boot == NULL || mapper == NULL || idx < 0)
        return shared_fail(shared, G7_AGX_SHARED_ERR_ARGUMENT, 0);
    if (shared->faulted)
        return shared_fail(shared, G7_AGX_SHARED_ERR_FAULT, 0);
    if (!shared->opened || shared->closed || shared->boot != boot)
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    if (shared->busy)
        return shared_fail(shared, G7_AGX_SHARED_ERR_BUSY, 0);
    if (shared->vms[idx].bound)
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    if (!boot_live(boot) ||
        boot->job_contexts != (UINT64_C(1) << shared->context))
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);

    cur_idx = role_index(shared->active_role);
    if (cur_idx < 0 || !shared->vms[cur_idx].bound)
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    active = &shared->vms[cur_idx];

    if (!ttbr_matches_ctx(ttb0, shared->context) ||
        !ttbr_matches_ctx(ttb1, shared->context) ||
        ttb0 == ttb1 || ttb0 == active->ttb0 || ttb1 == active->ttb1 ||
        mapper == active->mapper)
        return shared_fail(shared, G7_AGX_SHARED_ERR_ARGUMENT, 0);

    st = g7_agx_shared_job_check_disjoint(shared, spans, span_count);
    if (st != G7_AGX_SHARED_OK)
        return shared_fail(shared, st, 0);

    if (!agxw_g15_job_handoff_ready(&shared->job)) {
        G7S_ERR_LOG("g7s_attach_busy", shared->context,
                    shared->job.inflight_generation, shared->job.inflight_count);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_BUSY,
                                AGXW_G17_JOB_ERR_BUSY, shared->context, 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (!check_active_ttbat(shared, active, cur_ttbat)) {
        G7S_ERR_LOG("g7s_attach_drift", shared->context, cur_ttbat[0], cur_ttbat[1]);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, cur_ttbat[0], 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    memset(&jvm, 0, sizeof(jvm));
    jvm.context = shared->context;
    jvm.ttb0 = ttb0;
    jvm.ttb1 = ttb1;
    jvm.mapper = mapper;

    /* Map all 464 G15C driver objects into the incoming isolated VM with
     * allow_aliased=0 (fail closed on any VA collision with user spans). */
    st = agxw_g15_job_rebind_ex(&shared->job, &jvm, 0u);
    if (st != 0) {
        G7S_ERR_LOG("g7s_rebind_fail", (uint64_t)(uint32_t)st,
                    shared->job.handoff_detail, ttb0);
        g7_agx_shared_job_fault(shared, st, AGXW_G17_JOB_ERR_MAPPING,
                                shared->job.handoff_detail, 0);
        return shared_fail(shared, G7_AGX_SHARED_ERR_REBIND, st);
    }

    /* Publish incoming VM root under the Peterson handoff lock + ASID TLBI. */
    st = agxw_g15_boot_replace_context(boot, shared->context, ttb0, ttb1);
    if (st != 0) {
        G7S_ERR_LOG("g7s_attach_replace", shared->context,
                    (uint64_t)(uint32_t)st, ttb0);
        g7_agx_shared_job_fault(shared, st, AGXW_G17_JOB_ERR_STATE, ttb0, 0);
        return shared_fail(shared, G7_AGX_SHARED_ERR_PUBLISH, st);
    }

    cur_ttbat[0] = 0u;
    cur_ttbat[1] = 0u;
    if (agxw_g17_boot_read_context(boot, shared->context, cur_ttbat) != 0 ||
        cur_ttbat[0] != ttb0 || cur_ttbat[1] != ttb1) {
        G7S_ERR_LOG("g7s_attach_verify", shared->context,
                    cur_ttbat[0], cur_ttbat[1]);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, cur_ttbat[0], 0);
        return shared_fail(shared, G7_AGX_SHARED_ERR_PUBLISH, -1);
    }

    record_spans(shared, spans, span_count);
    shared->vms[idx].role = role;
    shared->vms[idx].context = shared->context;
    shared->vms[idx].ttb0 = ttb0;
    shared->vms[idx].ttb1 = ttb1;
    shared->vms[idx].mapper = mapper;
    shared->vms[idx].bound = 1u;
    shared->active_role = role;
    shared->rebind_count++;
    shared->switches++;
    shared->last_error = G7_AGX_SHARED_OK;
    shared->last_upstream_status = 0;
    return G7_AGX_SHARED_OK;
}

int g7_agx_shared_job_acquire(struct g7_agx_shared_job *shared, uint32_t role)
{
    int idx = role_index(role);
    int cur_idx;
    struct g7_agx_shared_vm *target;
    struct g7_agx_shared_vm *active;
    uint64_t cur_ttbat[2] = {0u, 0u};

    if (shared == NULL || idx < 0)
        return shared_fail(shared, G7_AGX_SHARED_ERR_ARGUMENT, 0);
    if (shared->faulted)
        return shared_fail(shared, G7_AGX_SHARED_ERR_FAULT, 0);
    if (!shared->opened || shared->closed)
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    if (shared->busy)
        return shared_fail(shared, G7_AGX_SHARED_ERR_BUSY, 0);

    target = &shared->vms[idx];
    cur_idx = role_index(shared->active_role);
    if (!target->bound || cur_idx < 0 || !shared->vms[cur_idx].bound)
        return shared_fail(shared, G7_AGX_SHARED_ERR_STATE, 0);
    active = &shared->vms[cur_idx];

    if (!boot_live(shared->boot) || !shared->job.published || shared->job.faulted) {
        G7S_ERR_LOG("g7s_acq_state", role,
                    shared->boot != NULL ? (uint64_t)shared->boot->faulted : 0u,
                    (uint64_t)shared->job.faulted);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, role, 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (!agxw_g15_job_handoff_ready(&shared->job)) {
        G7S_ERR_LOG("g7s_acq_not_idle", role,
                    shared->job.inflight_generation, shared->job.inflight_count);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_BUSY,
                                AGXW_G17_JOB_ERR_BUSY,
                                shared->job.inflight_generation, 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (!check_active_ttbat(shared, active, cur_ttbat)) {
        G7S_ERR_LOG("g7s_acq_drift", shared->context, cur_ttbat[0], active->ttb0);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, cur_ttbat[0], 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (shared->active_role != role) {
        struct agxw_g17_job_vm jvm;
        int st;

        memset(&jvm, 0, sizeof(jvm));
        jvm.context = shared->context;
        jvm.ttb0 = target->ttb0;
        jvm.ttb1 = target->ttb1;
        jvm.mapper = target->mapper;

        st = agxw_g15_job_handoff_fast(&shared->job, &jvm);
        if (st != 0) {
            G7S_ERR_LOG("g7s_handoff_fast", role, (uint64_t)(uint32_t)st,
                        target->ttb0);
            g7_agx_shared_job_fault(shared, st, AGXW_G17_JOB_ERR_STATE,
                                    target->ttb0, 0);
            return G7_AGX_SHARED_ERR_FAULT;
        }

        st = agxw_g15_boot_replace_context(shared->boot, shared->context,
                                           target->ttb0, target->ttb1);
        if (st != 0) {
            G7S_ERR_LOG("g7s_replace_ctx", role, (uint64_t)(uint32_t)st,
                        target->ttb0);
            g7_agx_shared_job_fault(shared, st, AGXW_G17_JOB_ERR_STATE,
                                    target->ttb0, 0);
            return G7_AGX_SHARED_ERR_FAULT;
        }

        cur_ttbat[0] = 0u;
        cur_ttbat[1] = 0u;
        if (agxw_g17_boot_read_context(shared->boot, shared->context, cur_ttbat) != 0 ||
            cur_ttbat[0] != target->ttb0 || cur_ttbat[1] != target->ttb1) {
            G7S_ERR_LOG("g7s_replace_verify", shared->context,
                        cur_ttbat[0], target->ttb0);
            g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                    AGXW_G17_JOB_ERR_STATE, cur_ttbat[0], 0);
            return G7_AGX_SHARED_ERR_FAULT;
        }

        shared->active_role = role;
        shared->fast_handoff_count++;
        shared->switches++;
    }

    shared->busy = 1u;
    shared->last_error = G7_AGX_SHARED_OK;
    shared->last_upstream_status = 0;
    return G7_AGX_SHARED_OK;
}

void g7_agx_shared_job_release(struct g7_agx_shared_job *shared)
{
    if (shared == NULL)
        return;
    shared->busy = 0u;
}

int g7_agx_shared_job_idle(struct g7_agx_shared_job *shared)
{
    int cur_idx;
    const struct g7_agx_shared_vm *active;
    uint64_t cur_ttbat[2] = {0u, 0u};

    if (shared == NULL || !shared->opened || shared->closed || shared->faulted ||
        !boot_live(shared->boot) || !shared->job.published || shared->job.faulted)
        return G7_AGX_SHARED_ERR_STATE;
    if (shared->busy)
        return G7_AGX_SHARED_ERR_BUSY;

    cur_idx = role_index(shared->active_role);
    if (cur_idx < 0 || !shared->vms[cur_idx].bound)
        return G7_AGX_SHARED_ERR_STATE;
    active = &shared->vms[cur_idx];

    if (!agxw_g15_job_retirement_proven(&shared->job)) {
        G7S_ERR_LOG("g7s_idle_busy", shared->context,
                    shared->job.inflight_generation, shared->job.inflight_count);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_BUSY,
                                AGXW_G17_JOB_ERR_BUSY,
                                shared->job.inflight_generation, 1);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (!check_active_ttbat(shared, active, cur_ttbat)) {
        G7S_ERR_LOG("g7s_idle_drift", shared->context, cur_ttbat[0], active->ttb0);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_STATE,
                                AGXW_G17_JOB_ERR_STATE, cur_ttbat[0], 0);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    if (agxw_g15_boot_poll(shared->boot) != 0 ||
        agxw_g15_boot_halted(shared->boot) != 0 ||
        shared->boot->faulted || shared->job.faulted) {
        G7S_ERR_LOG("g7s_idle_fault", shared->context,
                    (uint64_t)shared->boot->faulted,
                    (uint64_t)shared->job.faulted);
        g7_agx_shared_job_fault(shared, AGXW_G17_JOB_ERR_FIRMWARE,
                                AGXW_G17_JOB_ERR_FIRMWARE, shared->context, 1);
        return G7_AGX_SHARED_ERR_FAULT;
    }

    return G7_AGX_SHARED_OK;
}

void g7_agx_shared_job_close(struct g7_agx_shared_job *shared)
{
    if (shared == NULL)
        return;
    if (!shared->opened && shared->closed)
        return;

    if (shared->opened && !shared->faulted && shared->job.published) {
        if (shared->busy ||
            shared->job.inflight_generation != 0u ||
            shared->job.inflight_count != 0u ||
            !agxw_g15_job_retirement_proven(&shared->job)) {
            agxw_g15_job_fail_stop(&shared->job, AGXW_G17_JOB_ERR_STATE,
                                   (uint64_t)shared->active_role);
            shared->faulted = 1u;
        }
    }

    shared->busy = 0u;
    shared->closed = 1u;
}

void g7_agx_shared_job_get_status(const struct g7_agx_shared_job *shared,
                                  struct g7_agx_shared_job_status *out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (shared == NULL)
        return;
    out->opened = shared->opened;
    out->busy = shared->busy;
    out->faulted = shared->faulted;
    out->closed = shared->closed;
    out->context = shared->context;
    out->active_role = shared->active_role;
    out->present_bound = shared->vms[0].bound;
    out->render_bound = shared->vms[1].bound;
    out->switches = shared->switches;
    out->rebind_count = shared->rebind_count;
    out->fast_handoff_count = shared->fast_handoff_count;
    out->handoffs = shared->job.handoffs;
    out->span_count = shared->span_count;
    out->last_error = shared->last_error;
    out->last_upstream_status = shared->last_upstream_status;
    out->present_ttb0 = shared->vms[0].ttb0;
    out->present_ttb1 = shared->vms[0].ttb1;
    out->render_ttb0 = shared->vms[1].ttb0;
    out->render_ttb1 = shared->vms[1].ttb1;
}
