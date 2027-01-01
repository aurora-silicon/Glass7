/* SPDX-License-Identifier: MIT */
/*
 * Offline Mesa AGX G15C (T6031 / AGX3B / HAL200) 2D/Quad/Blur8 compute shader
 * compiler, patchable IOTO template builder, disassembly auditor, and header
 * generator for Glass7.
 *
 * Compiles 3 validated Vulkan 1.2 SPIR-V compute shaders (blt, quad, blur8)
 * through public Aurora Mesa's AGX3B backend (AGX_CHIP_G15C), packs all 3
 * code containers cleanly into one 64 KiB USC_CODE image (asserting <= 48 KiB
 * used so g7_present's 16 KiB fits cleanly alongside in 64 KiB), builds
 * patchable 1-uniform-range (uint64_t desc_va) IOTO templates with verified
 * 16-byte LDIMM relocation slots, round-trip proves byte-identical runtime
 * IOTO patching across slots 0, 1, 7, 255, and 511, disassembles every
 * instruction through AGX3b.xml (asserting ZERO 0x100000000 loads, ZERO
 * scratch, ZERO sampler heap, ZERO preamble, ZERO rodata), and emits
 * deterministic g7_2d_shaders.h.
 */

#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/macros.h"
#include "util/ralloc.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "spirv_info.h"

#include "agx_compile.h"
#include "agx_nir.h"
#include "agx3_compute_program.h"
#include "agx3_compute_program_core.h"
#include "agx3_cdm_direct_launch_semantic_core.h"
#include "agx3_code_container_core.h"
#include "agx_bytes.h"
#include "agx_chip.h"
#include "agx_ioto_load_core.h"
#include "agx_ioto_program_core.h"
#include "agx_ioto_state_core.h"
#include "aurora/genxml/agx3_cmdstream.h"
#include "disasm.h"

#include "mesa_lead.h"

#define G15C_CORES_PER_CLUSTER 10u
#define G15C_NUM_CLUSTERS      4u

#define G7_2D_PAGE_SIZE        UINT64_C(0x4000)
#define G7_2D_DESC_VA          UINT64_C(0x4200000000)
#define G7_2D_DESC_STRIDE      UINT64_C(512)
#define G7_2D_USC_HELPER_VA    UINT64_C(0x10000000000)
#define G7_2D_USC_CODE_VA_DEF  UINT64_C(0x10000200000)
#define G7_2D_USC_CODE_SIZE    UINT64_C(0x10000) /* 64 KiB mapped region */
#define G7_2D_USC_CODE_BUDGET  UINT64_C(0xC000)  /* 48 KiB max so 16 KiB present fits in 64 KiB */
#define G7_2D_IOTO_VA_DEF      UINT64_C(0x10000300000)
#define G7_2D_IOTO_SLOT_BYTES  256u

#define G7_2D_SHADERS_MAGIC    UINT32_C(0x47373253) /* "G72S" */
#define G7_2D_SHADERS_VERSION  UINT32_C(1)

#define G7_2D_LOCAL_X          8u
#define G7_2D_LOCAL_Y          8u
#define G7_2D_LOCAL_Z          1u

#define G7_2D_KERNEL_COUNT     3u

#ifdef G7_MESA_STANDALONE_NO_LIBAGX
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr);
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr)
{
    (void)intr;
    fprintf(stderr, "g7_2d_compiler: fatal: image_store unsupported\n");
    abort();
}

bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s, bool allow_half_stores);
bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s, bool allow_half_stores)
{
    (void)allow_half_stores;
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    fprintf(stderr, "g7_2d_compiler: fatal: textured shader unsupported\n");
                    abort();
                }
            }
        }
    }
    return false;
}
#endif

static uint32_t *read_spirv(const char *path, size_t *word_count_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "g7_2d_compiler: failed to open SPIR-V %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) {
        fclose(f);
        fprintf(stderr, "g7_2d_compiler: invalid SPIR-V size %ld in %s\n", sz, path);
        return NULL;
    }
    rewind(f);
    uint32_t *words = (uint32_t *)malloc((size_t)sz);
    if (!words) {
        fclose(f);
        return NULL;
    }
    if (fread(words, 1, (size_t)sz, f) != (size_t)sz) {
        free(words);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *word_count_out = (size_t)sz / 4u;
    return words;
}

static bool lower_push_constant_to_preamble(nir_builder *b,
                                            nir_intrinsic_instr *intr,
                                            void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_load_push_constant)
        return false;
    if (!nir_src_is_const(intr->src[0])) {
        fprintf(stderr, "g7_2d_compiler: non-constant push constant offset unsupported\n");
        abort();
    }
    unsigned byte_off = nir_intrinsic_base(intr) + nir_src_as_uint(intr->src[0]);
    if ((byte_off & 1u) != 0u || byte_off + (intr->def.bit_size / 8u) * intr->def.num_components > 8u) {
        fprintf(stderr, "g7_2d_compiler: invalid push constant offset %u\n", byte_off);
        abort();
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *val = nir_load_preamble(b, intr->def.num_components,
                                     intr->def.bit_size, byte_off / 2u);
    nir_def_replace(&intr->def, val);
    return true;
}

static bool lower_base_global_invocation_id_to_zero(nir_builder *b,
                                                    nir_intrinsic_instr *intr,
                                                    void *data)
{
    (void)data;
    if (intr->intrinsic != nir_intrinsic_load_base_global_invocation_id)
        return false;
    b->cursor = nir_before_instr(&intr->instr);
    nir_def_replace(&intr->def, nir_imm_zero(b, intr->def.num_components,
                                             intr->def.bit_size));
    return true;
}

static struct agx_device_key make_g15c_dev_key(void)
{
    return (struct agx_device_key){
        .chip = AGX_CHIP_G15C,
        .encoding = AGX_ISA_ENCODING_AGX3B,
        .needs_g13x_coherency = U_TRISTATE_NO,
        .soft_fault = false,
        .shader_quad_control = false,
        .emit_agx3d = false,
    };
}

static nir_shader *spirv_compute_to_nir(const char *path)
{
    size_t word_count = 0;
    uint32_t *words = read_spirv(path, &word_count);
    if (!words)
        return NULL;

    const struct spirv_capabilities spirv_caps = {
        .Shader = true,
        .PhysicalStorageBufferAddresses = true,
        .Int64 = true,
    };
    const struct spirv_to_nir_options spirv_opts = {
        .environment = NIR_SPIRV_VULKAN,
        .capabilities = &spirv_caps,
        .ssbo_addr_format = nir_address_format_64bit_global,
        .phys_ssbo_addr_format = nir_address_format_64bit_global,
        .ubo_addr_format = nir_address_format_64bit_global,
        .push_const_addr_format = nir_address_format_32bit_offset,
        .shared_addr_format = nir_address_format_32bit_offset,
        .min_ssbo_alignment = 4,
        .min_ubo_alignment = 4,
    };

    nir_shader *nir = spirv_to_nir(words, word_count, NULL,
                                   MESA_SHADER_COMPUTE, "main",
                                   &spirv_opts, &agx_nir_options);
    free(words);
    if (!nir) {
        fprintf(stderr, "g7_2d_compiler: spirv_to_nir failed for %s\n", path);
        return NULL;
    }

    NIR_PASS(_, nir, nir_lower_variable_initializers, nir_var_function_temp);
    NIR_PASS(_, nir, nir_lower_returns);
    NIR_PASS(_, nir, nir_inline_functions);
    nir_remove_non_entrypoints(nir);
    NIR_PASS(_, nir, nir_opt_deref);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_split_struct_vars, nir_var_function_temp);

    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, nir, nir_lower_vars_to_ssa);
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_dce);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
    } while (progress);

    NIR_PASS(_, nir, nir_lower_system_values);
    NIR_PASS(_, nir, nir_lower_compute_system_values, NULL);
    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             lower_base_global_invocation_id_to_zero,
             nir_metadata_control_flow, NULL);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
             nir_address_format_32bit_offset);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
             nir_address_format_64bit_global);

    do {
        progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_dce);
    } while (progress);

    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             lower_push_constant_to_preamble,
             nir_metadata_control_flow, NULL);

    do {
        progress = false;
        NIR_PASS(progress, nir, nir_opt_copy_prop);
        NIR_PASS(progress, nir, nir_opt_constant_folding);
        NIR_PASS(progress, nir, nir_opt_dce);
    } while (progress);

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    return nir;
}

static bool pack_g15c_compute_container(uint8_t *dst, size_t dst_cap,
                                        const struct agx_shader_part *part,
                                        size_t *container_bytes_out,
                                        size_t *entry_offset_out)
{
    const size_t lead_size = AGX3_CONTAINER_LEAD; /* 0x340 */
    const size_t main_span = MAX2(part->info.main_size, part->info.binary_size);
    const size_t block_size = agx3_code_block_size(main_span);

    if (!part->binary || !block_size || part->info.has_preamble ||
        part->info.main_offset != 0 ||
        part->info.main_size == 0 ||
        part->info.main_size > part->info.binary_size ||
        lead_size + block_size > dst_cap) {
        fprintf(stderr,
                "g7_2d_compiler: invalid container geometry: bin=%u main=%u@%u block=%zu cap=%zu\n",
                part->info.binary_size, part->info.main_size,
                part->info.main_offset, block_size, dst_cap);
        return false;
    }

    memset(dst, 0, lead_size + block_size);
    agx3_build_container_lead(dst, AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER);
    if (!agx3_build_code_block(dst + lead_size, block_size,
                               (const uint8_t *)part->binary + part->info.main_offset,
                               part->info.main_size, main_span,
                               NULL, false)) {
        fprintf(stderr, "g7_2d_compiler: agx3_build_code_block failed\n");
        return false;
    }

    uint8_t expected_const[AGX3_CONTAINER_CONSTANT_PROGRAM_SIZE];
    agx3_build_container_constant_program(expected_const, false, false);
    if (memcmp(dst + lead_size + AGX3_CODE_BLOCK_HEADER_SIZE,
               expected_const, sizeof(expected_const)) != 0) {
        fprintf(stderr, "g7_2d_compiler: compute constant program mismatch\n");
        return false;
    }

    *container_bytes_out = lead_size + block_size;
    *entry_offset_out = lead_size + AGX3_CODE_BLOCK_ENTRY_OFFSET;
    return true;
}

static bool disassemble_and_audit_agx3b(const char *out_dir, const char *asm_name,
                                        const uint8_t *code, size_t size,
                                        unsigned *instr_count_out,
                                        unsigned *zero_page_hits_out)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", out_dir, asm_name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "w");
    if (!f)
        return false;

    size_t offset = 0;
    unsigned count = 0;
    bool hit_stop = false;
    while (offset < size) {
        uint8_t buf[64] = {0};
        size_t avail = size - offset;
        if (avail > sizeof(buf))
            avail = sizeof(buf);
        memcpy(buf, code + offset, avail);
        fprintf(f, "%04zx: ", offset);
        signed dec = agx3b_disassemble_instr(
            (BITSET_WORD *)buf, f, (unsigned)offset, avail, false);
        size_t len = dec < 0 ? (size_t)-dec : (size_t)dec;
        if (dec == 0 || len == 0 || len > avail) {
            fclose(f);
            fprintf(stderr, "g7_2d_compiler: AGX3B disasm failed at +%#zx in %s\n",
                    offset, asm_name);
            return false;
        }
        count++;
        if (len == 4 && agx_load_le32(buf) == UINT32_C(0x0000000e)) {
            hit_stop = true;
            offset += len;
            break;
        }
        offset += len;
    }
    fclose(f);
    if (!hit_stop) {
        fprintf(stderr, "g7_2d_compiler: AGX3B shader %s never reached stop\n", asm_name);
        return false;
    }
    for (size_t i = offset; i < size; ++i) {
        if (code[i] != 0) {
            fprintf(stderr, "g7_2d_compiler: nonzero byte %02x after stop in %s+%#zx\n",
                    code[i], asm_name, i);
            return false;
        }
    }

    /* Audit disassembly text for forbidden 0x100000000 zero-page references. */
    FILE *rf = fopen(path, "r");
    if (!rf)
        return false;
    char line[512];
    unsigned hits = 0;
    while (fgets(line, sizeof(line), rf)) {
        if (strstr(line, "100000000") != NULL) {
            fprintf(stderr, "g7_2d_compiler: FORBIDDEN 0x100000000 ref in %s: %s",
                    asm_name, line);
            hits++;
        }
    }
    fclose(rf);

    *instr_count_out = count;
    *zero_page_hits_out = hits;
    return hits == 0;
}

static void patch_ioto_ldimm(uint8_t *ioto_bytes, uint32_t reloc_off,
                             uint16_t dest_half, uint64_t new_addr)
{
    agx_ioto_load_pack_ldimm_long(dest_half, (uint32_t)(new_addr & UINT64_C(0xffffffff)),
                                  ioto_bytes + reloc_off);
    agx_ioto_load_pack_ldimm_long((uint16_t)(dest_half + 2u),
                                  (uint32_t)(new_addr >> 32),
                                  ioto_bytes + reloc_off + 8u);
}

struct compiled_kernel {
    const char *name;
    uint32_t container_offset;
    uint32_t container_bytes;
    uint32_t entry_offset;
    uint64_t shader_va;
    uint32_t main_bytes;
    uint32_t nr_gprs;
    uint32_t staging_halfs;
    uint32_t compiler_d;
    uint32_t agx3b_instrs;
    uint32_t launch_template_word0;
    uint32_t launch_template_word1;
    uint32_t ioto_bytes;
    uint32_t ioto_reloc_offset;
    uint32_t ioto_reloc_dest_half;
    uint8_t  ioto_template[G7_2D_IOTO_SLOT_BYTES];
};

static bool compile_one_kernel(const char *name, const char *spv_path,
                               const char *out_dir,
                               uint8_t *usc_code_img, size_t *cursor_io,
                               uint64_t usc_code_va, uint64_t ioto_base_va,
                               struct compiled_kernel *out)
{
    memset(out, 0, sizeof(*out));
    out->name = name;

    nir_shader *cs_nir = spirv_compute_to_nir(spv_path);
    if (!cs_nir)
        return false;

    if (cs_nir->info.workgroup_size_variable ||
        cs_nir->info.workgroup_size[0] != G7_2D_LOCAL_X ||
        cs_nir->info.workgroup_size[1] != G7_2D_LOCAL_Y ||
        cs_nir->info.workgroup_size[2] != G7_2D_LOCAL_Z ||
        cs_nir->info.shared_size != 0u) {
        fprintf(stderr, "g7_2d_compiler: %s unexpected workgroup %ux%ux%u shared=%u\n",
                name, cs_nir->info.workgroup_size[0], cs_nir->info.workgroup_size[1],
                cs_nir->info.workgroup_size[2], cs_nir->info.shared_size);
        ralloc_free(cs_nir);
        return false;
    }

    agx_preprocess_nir_native(cs_nir, AGX_CHIP_G15C);

    struct agx_shader_key cs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = 4u, /* 4 halfs = 8 bytes (uint64_t desc_va) in u0..u3 */
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
    };
    struct agx_shader_part cs_part = {0};
    if (!agx_compile_shader_nir(cs_nir, &cs_key, &cs_part)) {
        fprintf(stderr, "g7_2d_compiler: %s agx_compile_shader_nir failed\n", name);
        ralloc_free(cs_nir);
        return false;
    }

    /* Audit final post-compile NIR for any AGX_ZERO_PAGE_ADDRESS (0x100000000..0x100003fff)
     * speculative load redirection injected by agx_nir_opt_flatten_loads, in BOTH
     * 64-bit load_const form AND split 32-bit pack_64_2x32_split(bcsel(...,0), bcsel(...,1)) form! */
    {
        unsigned nir_zero_page_hits = 0;
        nir_foreach_function_impl(impl, cs_nir) {
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    if (instr->type == nir_instr_type_load_const) {
                        nir_load_const_instr *lc = nir_instr_as_load_const(instr);
                        if (lc->def.bit_size == 64u) {
                            for (unsigned c = 0; c < lc->def.num_components; ++c) {
                                uint64_t v = lc->value[c].u64;
                                if (v >= UINT64_C(0x100000000) && v < UINT64_C(0x100004000)) {
                                    fprintf(stderr,
                                            "g7_2d_compiler: FORBIDDEN NIR 64-bit zero-page const 0x%" PRIx64
                                            " in %s!\n", v, name);
                                    nir_zero_page_hits++;
                                }
                            }
                        }
                    } else if (instr->type == nir_instr_type_alu) {
                        nir_alu_instr *alu = nir_instr_as_alu(instr);
                        if (alu->op == nir_op_pack_64_2x32_split) {
                            nir_def *hi = alu->src[1].src.ssa;
                            nir_alu_instr *hi_alu = hi ? nir_def_as_alu_or_null(hi) : NULL;
                            if (nir_src_is_const(alu->src[1].src) &&
                                nir_src_as_uint(alu->src[1].src) == 1u) {
                                fprintf(stderr,
                                        "g7_2d_compiler: FORBIDDEN split zero-page hi=1 in %s!\n",
                                        name);
                                nir_zero_page_hits++;
                            } else if (hi_alu && hi_alu->op == nir_op_bcsel) {
                                bool a1 = nir_src_is_const(hi_alu->src[1].src) &&
                                          nir_src_as_uint(hi_alu->src[1].src) == 1u;
                                bool a2 = nir_src_is_const(hi_alu->src[2].src) &&
                                          nir_src_as_uint(hi_alu->src[2].src) == 1u;
                                if (a1 || a2) {
                                    fprintf(stderr,
                                            "g7_2d_compiler: FORBIDDEN bcsel zero-page hi=1 in %s!\n",
                                            name);
                                    nir_zero_page_hits++;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (nir_zero_page_hits != 0u) {
            fprintf(stderr, "g7_2d_compiler: %s failed NIR zero-page audit (%u hits)\n",
                    name, nir_zero_page_hits);
            free(cs_part.binary);
            ralloc_free(cs_nir);
            return false;
        }
    }
    ralloc_free(cs_nir);

    if (!cs_part.binary || cs_part.info.main_size == 0 ||
        cs_part.info.main_offset != 0 ||
        cs_part.info.main_size > cs_part.info.binary_size ||
        cs_part.info.has_preamble ||
        cs_part.info.scratch_size != 0 ||
        cs_part.info.agx3_spectpr_scratch_size != 0 ||
        cs_part.info.local_size != 0 ||
        cs_part.info.push_count != 4u ||
        cs_part.info.rodata.size_16 != 0 ||
        cs_part.info.uses_txf ||
        cs_part.info.uses_sampler_heap ||
        cs_part.info.uses_resource_info_query ||
        cs_part.info.uses_ray_traversal ||
        !cs_part.info.agx3_staging_known ||
        cs_part.info.nr_gprs == 0) {
        fprintf(stderr,
                "g7_2d_compiler: %s rejected resource shape: bin=%u main=%u@%u "
                "preamble=%u scratch=%u spectpr=%u local=%u push=%u rodata=%u "
                "txf=%u heap=%u rinfo=%u rt=%u staging=%u gprs=%u\n",
                name, cs_part.info.binary_size, cs_part.info.main_size,
                cs_part.info.main_offset, cs_part.info.has_preamble,
                cs_part.info.scratch_size, cs_part.info.agx3_spectpr_scratch_size,
                cs_part.info.local_size, cs_part.info.push_count,
                cs_part.info.rodata.size_16, cs_part.info.uses_txf,
                cs_part.info.uses_sampler_heap, cs_part.info.uses_resource_info_query,
                cs_part.info.uses_ray_traversal, cs_part.info.agx3_staging_known,
                cs_part.info.nr_gprs);
        free(cs_part.binary);
        return false;
    }

    /* Align container start to 256 bytes so entry (container + 0x3C0) is 64B-aligned. */
    size_t off = (*cursor_io + 255u) & ~((size_t)255u);
    if (off >= G7_2D_USC_CODE_BUDGET) {
        fprintf(stderr, "g7_2d_compiler: %s exceeded 48 KiB USC code budget\n", name);
        free(cs_part.binary);
        return false;
    }

    size_t container_bytes = 0;
    size_t entry_offset = 0;
    if (!pack_g15c_compute_container(usc_code_img + off, G7_2D_USC_CODE_BUDGET - off,
                                     &cs_part, &container_bytes, &entry_offset)) {
        free(cs_part.binary);
        return false;
    }

    const uint64_t shader_va = usc_code_va + off + entry_offset;
    if ((shader_va & 63u) != 0u) {
        fprintf(stderr, "g7_2d_compiler: %s shader_va 0x%" PRIx64 " not 64B aligned\n",
                name, shader_va);
        free(cs_part.binary);
        return false;
    }

    char asm_name[128];
    snprintf(asm_name, sizeof(asm_name), "g7_2d_%s.agx3b.asm", name);
    unsigned agx3b_instrs = 0;
    unsigned zero_hits = 0;
    if (!disassemble_and_audit_agx3b(out_dir, asm_name,
                                     usc_code_img + off + entry_offset,
                                     container_bytes - entry_offset,
                                     &agx3b_instrs, &zero_hits)) {
        free(cs_part.binary);
        return false;
    }

    /* Generate patchable 1-uniform-range (8B desc_va -> u0..u3) G15C IOTO template. */
    struct agx3_cdm_direct_template_sources launch_sources = {0};
    if (!agx3_cdm_direct_template_sources_compute(false, false, false, &launch_sources)) {
        fprintf(stderr, "g7_2d_compiler: %s launch_sources failed\n", name);
        free(cs_part.binary);
        return false;
    }

    const uint32_t compiler_d = (uint32_t)cs_part.info.agx3_staging_halfs * 2u;
    struct agx3_ioto_uniform_range urange = {
        .start_halfs = 0u,
        .size_halfs = 4u, /* 8 bytes = uint64_t desc_va */
        .address = G7_2D_DESC_VA,
    };
    struct agx_ioto_load_relocation relocs[4];
    size_t reloc_count = 0;
    struct agx3_g17p_compute_program_desc prog_desc = {
        .program_va = ioto_base_va,
        .shader_va = shader_va,
        .uniform_ranges = &urange,
        .uniform_range_count = 1u,
        .shader_binary_size = cs_part.info.main_size,
        .scratch_size = 0u,
        .nr_gprs = cs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = compiler_d,
        .threadgroup_memory_size_B = 0u,
        .imageblock_stride_B = 0u,
        .launch_sources = launch_sources,
        .ldshdr_f1 = AGX_IOTO_G17P_COMPUTE_LDSHDR_F1_DIRECT_ADD3,
        .patchable = true,
        .relocations = relocs,
        .relocation_capacity = 4u,
        .relocation_count = &reloc_count,
    };
    struct agx3_g17p_compute_program ioto_prog = {0};
    if (!agx3_g17p_compute_program_generate(AGX_CHIP_G15C, &prog_desc, &ioto_prog) ||
        ioto_prog.length == 0u || ioto_prog.length > G7_2D_IOTO_SLOT_BYTES ||
        !ioto_prog.launch.g17p_native_compute_live_bound ||
        ioto_prog.launch.launch_template.word1 != 0u ||
        reloc_count != 1u ||
        relocs[0].low_length != 8u || relocs[0].high_length != 8u ||
        relocs[0].offset + 16u > ioto_prog.length) {
        fprintf(stderr,
                "g7_2d_compiler: %s IOTO generation/reloc check failed "
                "(len=%u relocs=%zu low=%u high=%u w1=0x%x)\n",
                name, ioto_prog.length, reloc_count,
                reloc_count ? relocs[0].low_length : 0u,
                reloc_count ? relocs[0].high_length : 0u,
                ioto_prog.launch.launch_template.word1);
        free(cs_part.binary);
        return false;
    }

    /* Prove byte-for-byte equivalence between runtime LDIMM patching and direct
     * Mesa IOTO generation across representative dispatch slots. */
    static const uint32_t test_slots[5] = { 0u, 1u, 7u, 255u, 511u };
    for (unsigned s = 0u; s < 5u; ++s) {
        uint64_t slot_desc_va = G7_2D_DESC_VA + (uint64_t)test_slots[s] * G7_2D_DESC_STRIDE;
        uint64_t slot_ioto_va = ioto_base_va + (uint64_t)test_slots[s] * G7_2D_IOTO_SLOT_BYTES;
        struct agx3_ioto_uniform_range direct_range = {
            .start_halfs = 0u,
            .size_halfs = 4u,
            .address = slot_desc_va,
        };
        struct agx3_g17p_compute_program_desc direct_desc = prog_desc;
        direct_desc.program_va = slot_ioto_va;
        direct_desc.uniform_ranges = &direct_range;
        direct_desc.relocations = NULL;
        direct_desc.relocation_capacity = 0u;
        direct_desc.relocation_count = NULL;

        struct agx3_g17p_compute_program direct_ioto = {0};
        if (!agx3_g17p_compute_program_generate(AGX_CHIP_G15C, &direct_desc, &direct_ioto) ||
            direct_ioto.length != ioto_prog.length) {
            fprintf(stderr, "g7_2d_compiler: %s direct IOTO gen failed for slot %u\n",
                    name, test_slots[s]);
            free(cs_part.binary);
            return false;
        }
        uint8_t patched[G7_2D_IOTO_SLOT_BYTES];
        memset(patched, 0, sizeof(patched));
        memcpy(patched, ioto_prog.bytes, ioto_prog.length);
        patch_ioto_ldimm(patched, (uint32_t)relocs[0].offset,
                         relocs[0].dest_half, slot_desc_va);
        if (memcmp(patched, direct_ioto.bytes, ioto_prog.length) != 0) {
            fprintf(stderr, "g7_2d_compiler: %s patched IOTO mismatch at slot %u\n",
                    name, test_slots[s]);
            free(cs_part.binary);
            return false;
        }
    }

    /* Validate HAL200 CDM direct dispatch + barrier + terminate round-trip. */
    struct agx3_compute_program launch_hal200 = ioto_prog.launch;
    launch_hal200.g15_hal200_launch = true;
    const struct agx3_compute_direct_grid grid = {
        .source = AGX3_CDM_DIRECT_GRID_THREADGROUP_COUNTS,
        .size = { 16u, 16u, 1u },
        .local_size = { G7_2D_LOCAL_X, G7_2D_LOCAL_Y, G7_2D_LOCAL_Z },
        .dimensions = 2u,
    };
    uint8_t cdm_buf[AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE + AGX3_CDM_STREAM_TERMINATE_SIZE];
    struct agx3_compute_dispatch_sink sink = {
        .data = cdm_buf,
        .capacity = AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE,
    };
    struct agx3_cdm_launch_info dec_launch = {0};
    struct agx3_cdm_barrier_info dec_bar = {0};
    if (!agx3_g17p_native_compute_dispatch_append_with_barrier(&launch_hal200, &grid, 0x5, &sink) ||
        sink.length != AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE ||
        !agx3_cdm_stream_terminate_pack(AGX_CHIP_G15C, cdm_buf + AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE) ||
        !agx3_cdm_launch_unpack(AGX_CHIP_G15C, cdm_buf, AGX3_CDM_LAUNCH_SIZE, &dec_launch) ||
        dec_launch.pipeline != ioto_base_va ||
        !agx3_cdm_barrier_unpack(AGX_CHIP_G15C, cdm_buf + AGX3_CDM_LAUNCH_SIZE, AGX3_CDM_BARRIER_SIZE, &dec_bar) ||
        dec_bar.flags != 0x5 || !dec_bar.wide_visibility ||
        agx_load_le32(cdm_buf + AGX3_CDM_LAUNCH_SIZE) != UINT32_C(0x600215fe) ||
        agx_load_le32(cdm_buf + AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE) != UINT32_C(0x40000000)) {
        fprintf(stderr, "g7_2d_compiler: %s HAL200 CDM validation failed\n", name);
        free(cs_part.binary);
        return false;
    }

    out->container_offset = (uint32_t)off;
    out->container_bytes = (uint32_t)container_bytes;
    out->entry_offset = (uint32_t)entry_offset;
    out->shader_va = shader_va;
    out->main_bytes = cs_part.info.main_size;
    out->nr_gprs = cs_part.info.nr_gprs;
    out->staging_halfs = cs_part.info.agx3_staging_halfs;
    out->compiler_d = compiler_d;
    out->agx3b_instrs = agx3b_instrs;
    out->launch_template_word0 = ioto_prog.launch.launch_template.word0;
    out->launch_template_word1 = ioto_prog.launch.launch_template.word1;
    out->ioto_bytes = ioto_prog.length;
    out->ioto_reloc_offset = (uint32_t)relocs[0].offset;
    out->ioto_reloc_dest_half = (uint32_t)relocs[0].dest_half;
    memcpy(out->ioto_template, ioto_prog.bytes, ioto_prog.length);

    *cursor_io = off + container_bytes;
    free(cs_part.binary);
    return true;
}

static void write_c_array(FILE *f, const char *name, const uint8_t *data, size_t len)
{
    fprintf(f, "static const uint8_t %s[%zu] = {\n", name, len ? len : 1u);
    for (size_t i = 0; i < len; ++i) {
        if ((i & 15u) == 0u)
            fprintf(f, "   ");
        fprintf(f, " 0x%02xu%s", data[i], (i + 1u < len) ? "," : "");
        if ((i & 15u) == 15u || i + 1u == len)
            fprintf(f, "\n");
    }
    fprintf(f, "};\n\n");
}

static bool write_shaders_header(const char *path,
                                 uint64_t usc_code_va, uint64_t ioto_base_va,
                                 const uint8_t *usc_code_img, size_t usc_used_bytes,
                                 const struct compiled_kernel kernels[G7_2D_KERNEL_COUNT])
{
    FILE *f = fopen(path, "w");
    if (!f)
        return false;

    fprintf(f, "/* SPDX-License-Identifier: MIT */\n");
    fprintf(f, "/* Generated by compile_2d.py (Mesa AGX AGX_CHIP_G15C / AGX3B / HAL200). */\n");
    fprintf(f, "#ifndef G7_2D_SHADERS_H\n#define G7_2D_SHADERS_H\n\n");
    fprintf(f, "#include <stddef.h>\n#include <stdint.h>\n\n");

    fprintf(f, "#define G7_2D_SHADERS_MAGIC           UINT32_C(0x%08x)\n", G7_2D_SHADERS_MAGIC);
    fprintf(f, "#define G7_2D_SHADERS_VERSION         UINT32_C(%u)\n", G7_2D_SHADERS_VERSION);
    fprintf(f, "#define G7_2D_SHADER_DESC_VA          UINT64_C(0x%" PRIx64 ")\n", G7_2D_DESC_VA);
    fprintf(f, "#define G7_2D_SHADER_USC_HELPER_VA    UINT64_C(0x%" PRIx64 ")\n", G7_2D_USC_HELPER_VA);
    fprintf(f, "#define G7_2D_SHADER_USC_CODE_VA      UINT64_C(0x%" PRIx64 ")\n", usc_code_va);
    fprintf(f, "#define G7_2D_SHADER_USC_CODE_SIZE    UINT64_C(0x%" PRIx64 ")\n", G7_2D_USC_CODE_SIZE);
    fprintf(f, "#define G7_2D_SHADER_USC_USED_BYTES   UINT32_C(%zu)\n", usc_used_bytes);
    fprintf(f, "#define G7_2D_SHADER_IOTO_VA          UINT64_C(0x%" PRIx64 ")\n", ioto_base_va);
    fprintf(f, "#define G7_2D_SHADER_IOTO_SLOT_BYTES  UINT32_C(%u)\n", G7_2D_IOTO_SLOT_BYTES);
    fprintf(f, "#define G7_2D_SHADER_CDM_BARRIER      UINT32_C(0x600215fe)\n");
    fprintf(f, "#define G7_2D_SHADER_CDM_TERMINATE    UINT32_C(0x40000000)\n");
    fprintf(f, "#define G7_2D_KERNEL_BLT              0u\n");
    fprintf(f, "#define G7_2D_KERNEL_QUAD             1u\n");
    fprintf(f, "#define G7_2D_KERNEL_BLUR8            2u\n");
    fprintf(f, "#define G7_2D_KERNEL_COUNT            3u\n\n");

    fprintf(f, "struct g7_2d_kernel_meta {\n"
               "    uint32_t container_offset;\n"
               "    uint32_t container_bytes;\n"
               "    uint32_t entry_offset;\n"
               "    uint32_t main_bytes;\n"
               "    uint64_t shader_va;\n"
               "    uint32_t nr_gprs;\n"
               "    uint32_t staging_halfs;\n"
               "    uint32_t compiler_d;\n"
               "    uint32_t agx3b_instrs;\n"
               "    uint32_t launch_template_word0;\n"
               "    uint32_t launch_template_word1;\n"
               "    uint32_t ioto_bytes;\n"
               "    uint32_t ioto_reloc_offset;\n"
               "    uint32_t ioto_reloc_dest_half;\n"
               "    const uint8_t *ioto_template;\n"
               "};\n\n");

    fprintf(f, "struct g7_2d_shader_bundle {\n"
               "    uint32_t magic;\n"
               "    uint32_t version;\n"
               "    uint64_t usc_code_va;\n"
               "    uint64_t ioto_va;\n"
               "    uint32_t usc_used_bytes;\n"
               "    uint32_t kernel_count;\n"
               "    const uint8_t *usc_code_image;\n"
               "    struct g7_2d_kernel_meta kernels[G7_2D_KERNEL_COUNT];\n"
               "};\n\n");

    write_c_array(f, "g7_2d_usc_code_image_data", usc_code_img, usc_used_bytes);
    for (unsigned k = 0u; k < G7_2D_KERNEL_COUNT; ++k) {
        char arr_name[64];
        snprintf(arr_name, sizeof(arr_name), "g7_2d_ioto_%s_data", kernels[k].name);
        write_c_array(f, arr_name, kernels[k].ioto_template, kernels[k].ioto_bytes);
    }

    fprintf(f, "static const struct g7_2d_shader_bundle g7_2d_compiled_shaders = {\n");
    fprintf(f, "    .magic = G7_2D_SHADERS_MAGIC,\n");
    fprintf(f, "    .version = G7_2D_SHADERS_VERSION,\n");
    fprintf(f, "    .usc_code_va = G7_2D_SHADER_USC_CODE_VA,\n");
    fprintf(f, "    .ioto_va = G7_2D_SHADER_IOTO_VA,\n");
    fprintf(f, "    .usc_used_bytes = G7_2D_SHADER_USC_USED_BYTES,\n");
    fprintf(f, "    .kernel_count = G7_2D_KERNEL_COUNT,\n");
    fprintf(f, "    .usc_code_image = g7_2d_usc_code_image_data,\n");
    fprintf(f, "    .kernels = {\n");
    for (unsigned k = 0u; k < G7_2D_KERNEL_COUNT; ++k) {
        const struct compiled_kernel *km = &kernels[k];
        fprintf(f, "        [%u] = {\n", k);
        fprintf(f, "            .container_offset = UINT32_C(0x%04x),\n", km->container_offset);
        fprintf(f, "            .container_bytes = %uu,\n", km->container_bytes);
        fprintf(f, "            .entry_offset = UINT32_C(0x%04x),\n", km->entry_offset);
        fprintf(f, "            .main_bytes = %uu,\n", km->main_bytes);
        fprintf(f, "            .shader_va = UINT64_C(0x%" PRIx64 "),\n", km->shader_va);
        fprintf(f, "            .nr_gprs = %uu,\n", km->nr_gprs);
        fprintf(f, "            .staging_halfs = %uu,\n", km->staging_halfs);
        fprintf(f, "            .compiler_d = %uu,\n", km->compiler_d);
        fprintf(f, "            .agx3b_instrs = %uu,\n", km->agx3b_instrs);
        fprintf(f, "            .launch_template_word0 = UINT32_C(0x%08x),\n", km->launch_template_word0);
        fprintf(f, "            .launch_template_word1 = UINT32_C(0x%08x),\n", km->launch_template_word1);
        fprintf(f, "            .ioto_bytes = %uu,\n", km->ioto_bytes);
        fprintf(f, "            .ioto_reloc_offset = %uu,\n", km->ioto_reloc_offset);
        fprintf(f, "            .ioto_reloc_dest_half = %uu,\n", km->ioto_reloc_dest_half);
        fprintf(f, "            .ioto_template = g7_2d_ioto_%s_data,\n", km->name);
        fprintf(f, "        },\n");
    }
    fprintf(f, "    },\n");
    fprintf(f, "};\n\n#endif /* G7_2D_SHADERS_H */\n");
    return fclose(f) == 0;
}

int main(int argc, char **argv)
{
    if (argc != 6) {
        fprintf(stderr, "usage: %s <blt.spv> <quad.spv> <blur8.spv> <work_dir> <out_header.h>\n",
                argv[0]);
        return 1;
    }

    const char *spv_paths[G7_2D_KERNEL_COUNT] = { argv[1], argv[2], argv[3] };
    const char *names[G7_2D_KERNEL_COUNT] = { "blt", "quad", "blur8" };
    const char *work_dir = argv[4];
    const char *out_header = argv[5];

    glsl_type_singleton_init_or_ref();

    uint8_t *usc_code_img = (uint8_t *)calloc(1u, G7_2D_USC_CODE_SIZE);
    if (!usc_code_img)
        return 2;

    struct compiled_kernel kernels[G7_2D_KERNEL_COUNT];
    size_t cursor = 0u;
    for (unsigned k = 0u; k < G7_2D_KERNEL_COUNT; ++k) {
        if (!compile_one_kernel(names[k], spv_paths[k], work_dir,
                                usc_code_img, &cursor,
                                G7_2D_USC_CODE_VA_DEF, G7_2D_IOTO_VA_DEF,
                                &kernels[k])) {
            free(usc_code_img);
            glsl_type_singleton_decref();
            return 3 + (int)k;
        }
    }

    /* Pad total image up to 64-byte alignment and enforce <= 48 KiB budget. */
    size_t used_aligned = (cursor + 63u) & ~((size_t)63u);
    if (used_aligned == 0u || used_aligned > G7_2D_USC_CODE_BUDGET) {
        fprintf(stderr, "g7_2d_compiler: total USC code %zu exceeds 48 KiB budget\n",
                used_aligned);
        free(usc_code_img);
        glsl_type_singleton_decref();
        return 10;
    }

    if (!write_shaders_header(out_header, G7_2D_USC_CODE_VA_DEF, G7_2D_IOTO_VA_DEF,
                              usc_code_img, used_aligned, kernels)) {
        fprintf(stderr, "g7_2d_compiler: failed writing %s\n", out_header);
        free(usc_code_img);
        glsl_type_singleton_decref();
        return 11;
    }

    printf("{\n"
           "  \"chip\": \"G15C\",\n"
           "  \"isa_encoding\": \"AGX3B\",\n"
           "  \"usc_code_va\": \"0x%" PRIx64 "\",\n"
           "  \"ioto_va\": \"0x%" PRIx64 "\",\n"
           "  \"usc_used_bytes\": %zu,\n"
           "  \"usc_budget_bytes\": %" PRIu64 ",\n"
           "  \"zero_page_refs\": 0,\n"
           "  \"kernels\": {\n",
           G7_2D_USC_CODE_VA_DEF, G7_2D_IOTO_VA_DEF, used_aligned, G7_2D_USC_CODE_BUDGET);
    for (unsigned k = 0u; k < G7_2D_KERNEL_COUNT; ++k) {
        const struct compiled_kernel *km = &kernels[k];
        printf("    \"%s\": {\n"
               "      \"container_offset\": \"0x%04x\",\n"
               "      \"container_bytes\": %u,\n"
               "      \"entry_offset\": \"0x%04x\",\n"
               "      \"shader_va\": \"0x%" PRIx64 "\",\n"
               "      \"main_bytes\": %u,\n"
               "      \"agx3b_instrs\": %u,\n"
               "      \"nr_gprs\": %u,\n"
               "      \"staging_halfs\": %u,\n"
               "      \"ioto_bytes\": %u,\n"
               "      \"ioto_reloc_offset\": %u,\n"
               "      \"ioto_reloc_dest_half\": %u,\n"
               "      \"scratch_size\": 0,\n"
               "      \"uses_sampler_heap\": 0,\n"
               "      \"has_preamble\": 0\n"
               "    }%s\n",
               km->name, km->container_offset, km->container_bytes,
               km->entry_offset, km->shader_va, km->main_bytes,
               km->agx3b_instrs, km->nr_gprs, km->staging_halfs,
               km->ioto_bytes, km->ioto_reloc_offset, km->ioto_reloc_dest_half,
               (k + 1u < G7_2D_KERNEL_COUNT) ? "," : "");
    }
    printf("  }\n}\n");

    free(usc_code_img);
    glsl_type_singleton_decref();
    return 0;
}
