/* SPDX-License-Identifier: MIT */
/*
 * Offline Mesa AGX G15C (T6031 / AGX3B / HAL200) desktop present compute
 * shader compiler & packer for Glass7.
 *
 * Compiles validated Vulkan 1.2 SPIR-V (g7_present.comp.spv) through public
 * Aurora Mesa's AGX3B backend (AGX_CHIP_G15C), builds the 16 KiB 10-core x
 * 4-cluster USC helper base page, packs the G15C compute code container
 * (0x340 lead + compute constant program + 64B-padded AGX3B binary), generates
 * the 90-byte no-resource G15C compute Ioto program, packs & round-trip
 * validates HAL200 and legacy G15 CDM launch records, disassembles every
 * instruction through AGX3b.xml, and emits binary artifacts plus
 * g7_present_bundle.h.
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
#include "agx_ioto_program_core.h"
#include "agx_ioto_state_core.h"
#include "aurora/genxml/agx3_cmdstream.h"
#include "disasm.h"

#include "mesa_lead.h"

#define G15C_CORES_PER_CLUSTER 10u
#define G15C_NUM_CLUSTERS      4u

#define G7P_PAGE_SIZE          UINT64_C(0x4000)
#define G7P_PARAMS_VA          UINT64_C(0x4000000000)
#define G7P_SRC_VA             UINT64_C(0x5000000000)
#define G7P_DST_VA             UINT64_C(0x6000000000)
#define G7P_USC_HELPER_VA      UINT64_C(0x10000000000)
#define G7P_USC_HELPER_SIZE    UINT64_C(0x4000)
#define G7P_USC_WINDOW_END     (G7P_USC_HELPER_VA + (UINT64_C(1) << 32))
#define G7P_USC_CODE_VA_DEF    UINT64_C(0x10000100000)
#define G7P_USC_CODE_SIZE      UINT64_C(0x4000)

#define G7P_USC_IOTO_OFF       0x0000u
#define G7P_USC_IOTO_CAP       0x1000u
#define G7P_USC_CODE_OFF       0x1000u
#define G7P_USC_CODE_CAP       0x3000u

#define G7P_BUNDLE_MAGIC       UINT32_C(0x47375031) /* "G7P1" */
#define G7P_BUNDLE_VERSION     UINT32_C(1)

#define G7P_EXPECTED_LOCAL_X   8u
#define G7P_EXPECTED_LOCAL_Y   8u
#define G7P_EXPECTED_LOCAL_Z   1u

#ifdef G7_MESA_STANDALONE_NO_LIBAGX
/*
 * Fail-closed stubs for the two libagx-backed texture/image symbols referenced
 * by agx_compile.c when building LLVM-free from public Mesa source (--mesa-src).
 * The present compute shader uses only raw 64-bit global buffer loads/stores;
 * abort immediately if any texture or image_store instruction ever appears.
 */
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr);
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr)
{
    (void)intr;
    fprintf(stderr,
            "present_compiler: fatal: image_store requires --mesa-tools with libagx\n");
    abort();
}

bool agx_nir_pack_uniform_levels_ex(struct nir_shader *s,
                                    bool allow_half_stores)
{
    (void)allow_half_stores;
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type == nir_instr_type_tex) {
                    fprintf(stderr,
                            "present_compiler: fatal: textured shader requires "
                            "--mesa-tools with libagx\n");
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
        fprintf(stderr, "present_compiler: failed to open SPIR-V %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) {
        fclose(f);
        fprintf(stderr, "present_compiler: invalid SPIR-V size %ld in %s\n", sz, path);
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

static bool write_binary_file(const char *dir, const char *name,
                              const void *data, size_t size)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "present_compiler: failed to open %s for writing\n", path);
        return false;
    }
    if (size > 0 && fwrite(data, 1, size, f) != size) {
        fclose(f);
        return false;
    }
    return fclose(f) == 0;
}

static bool disassemble_agx3b(const char *dir, const char *name,
                              const uint8_t *code, size_t size,
                              unsigned *instr_count_out)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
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
            fprintf(stderr, "present_compiler: AGX3B disasm failed at +%#zx in %s\n",
                    offset, name);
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
        fprintf(stderr, "present_compiler: AGX3B shader %s never reached 0x0000000e stop\n",
                name);
        return false;
    }
    for (size_t i = offset; i < size; ++i) {
        if (code[i] != 0) {
            fprintf(stderr, "present_compiler: nonzero byte %02x after stop in %s+%#zx\n",
                    code[i], name, i);
            return false;
        }
    }
    *instr_count_out = count;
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
        fprintf(stderr, "present_compiler: spirv_to_nir failed for %s\n", path);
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
    /* NULL options -> has_base_workgroup_id = false, keeping
     * load_global_invocation_id as native hardware SR thread_position_in_grid.
     * Fold OpenCL-only load_base_global_invocation_id to zero (matching
     * Borealis hk_lower_base_global_invocation_id). */
    NIR_PASS(_, nir, nir_lower_compute_system_values, NULL);
    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             lower_base_global_invocation_id_to_zero,
             nir_metadata_control_flow, NULL);
    NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
             nir_address_format_64bit_global);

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
                "present_compiler: invalid code container geometry: bin=%u main=%u@%u block=%zu cap=%zu\n",
                part->info.binary_size, part->info.main_size,
                part->info.main_offset, block_size, dst_cap);
        return false;
    }

    memset(dst, 0, lead_size + block_size);
    agx3_build_container_lead(dst, AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER);
    /* fragment = false -> vertex/compute constant program at entry - 0x40. */
    if (!agx3_build_code_block(dst + lead_size, block_size,
                               (const uint8_t *)part->binary + part->info.main_offset,
                               part->info.main_size, main_span,
                               NULL, false)) {
        fprintf(stderr, "present_compiler: agx3_build_code_block failed\n");
        return false;
    }

    uint8_t expected_const[AGX3_CONTAINER_CONSTANT_PROGRAM_SIZE];
    agx3_build_container_constant_program(expected_const, false, false);
    if (memcmp(dst + lead_size + AGX3_CODE_BLOCK_HEADER_SIZE,
               expected_const, sizeof(expected_const)) != 0) {
        fprintf(stderr, "present_compiler: compute constant program mismatch\n");
        return false;
    }

    *container_bytes_out = lead_size + block_size;
    *entry_offset_out = lead_size + AGX3_CODE_BLOCK_ENTRY_OFFSET;
    return true;
}

static bool parse_u64_arg(const char *s, uint64_t *out)
{
    if (!s || !*s)
        return false;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno != 0 || !end || *end != '\0')
        return false;
    *out = (uint64_t)v;
    return true;
}

static void write_c_array(FILE *f, const char *name, const uint8_t *data, size_t len)
{
    fprintf(f, "static const uint8_t %s[%zu] = {\n", name, len ? len : 1u);
    if (len == 0) {
        fprintf(f, "    0x00u\n");
    } else {
        for (size_t i = 0; i < len; ++i) {
            if ((i & 15u) == 0u)
                fprintf(f, "   ");
            fprintf(f, " 0x%02xu%s", data[i], (i + 1u < len) ? "," : "");
            if ((i & 15u) == 15u || i + 1u == len)
                fprintf(f, "\n");
        }
    }
    fprintf(f, "};\n\n");
}

struct present_meta_out {
    uint64_t usc_code_va;
    uint64_t ioto_va;
    uint64_t container_va;
    uint64_t shader_va;
    uint32_t main_bytes;
    uint32_t container_bytes;
    uint32_t entry_offset;
    uint32_t ioto_bytes;
    uint32_t nr_gprs;
    uint32_t staging_halfs;
    uint32_t compiler_d;
    uint32_t scratch_size;
    uint32_t local_size_B;
    uint32_t agx3b_instrs;
    uint32_t launch_template_word0;
    uint32_t launch_template_word1;
    uint32_t cdm_header_hal200[4];
    uint32_t cdm_header_legacy[4];
    uint32_t cdm_barrier_strong_wide;
    uint32_t cdm_barrier_ordering;
    uint32_t cdm_terminate;
};

static bool write_bundle_header(const char *dir,
                                const struct present_meta_out *m,
                                const uint8_t *usc_helper,
                                const uint8_t *usc_code,
                                const uint8_t *ioto,
                                const uint8_t *container,
                                const uint8_t *main_code)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/g7_present_bundle.h", dir);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "w");
    if (!f)
        return false;

    fprintf(f, "/* Generated by g7_present_compiler (Mesa AGX AGX_CHIP_G15C / AGX3B). Do not commit. */\n");
    fprintf(f, "#ifndef G7_PRESENT_BUNDLE_H\n#define G7_PRESENT_BUNDLE_H\n\n");
    fprintf(f, "#include <stddef.h>\n#include <stdint.h>\n\n");

    fprintf(f, "#define G7P_BUNDLE_MAGIC            UINT32_C(0x%08x)\n", G7P_BUNDLE_MAGIC);
    fprintf(f, "#define G7P_BUNDLE_VERSION          UINT32_C(%u)\n", G7P_BUNDLE_VERSION);
    fprintf(f, "#define G7P_PARAMS_VA               UINT64_C(0x%" PRIx64 ")\n", G7P_PARAMS_VA);
    fprintf(f, "#define G7P_SRC_VA                  UINT64_C(0x%" PRIx64 ")\n", G7P_SRC_VA);
    fprintf(f, "#define G7P_DST_VA                  UINT64_C(0x%" PRIx64 ")\n", G7P_DST_VA);
    fprintf(f, "#define G7P_USC_HELPER_VA           UINT64_C(0x%" PRIx64 ")\n", G7P_USC_HELPER_VA);
    fprintf(f, "#define G7P_USC_HELPER_SIZE         UINT64_C(0x%" PRIx64 ")\n", G7P_USC_HELPER_SIZE);
    fprintf(f, "#define G7P_USC_CODE_VA             UINT64_C(0x%" PRIx64 ")\n", m->usc_code_va);
    fprintf(f, "#define G7P_USC_CODE_SIZE           UINT64_C(0x%" PRIx64 ")\n", G7P_USC_CODE_SIZE);
    fprintf(f, "#define G7P_USC_IOTO_OFF            UINT32_C(0x%04x)\n", G7P_USC_IOTO_OFF);
    fprintf(f, "#define G7P_USC_CODE_OFF            UINT32_C(0x%04x)\n", G7P_USC_CODE_OFF);
    fprintf(f, "#define G7P_LOCAL_SIZE_X            %uu\n", G7P_EXPECTED_LOCAL_X);
    fprintf(f, "#define G7P_LOCAL_SIZE_Y            %uu\n", G7P_EXPECTED_LOCAL_Y);
    fprintf(f, "#define G7P_LOCAL_SIZE_Z            %uu\n", G7P_EXPECTED_LOCAL_Z);
    fprintf(f, "#define G7P_CDM_LAUNCH_BYTES        40u\n");
    fprintf(f, "#define G7P_CDM_DISPATCH_BYTES      48u\n");
    fprintf(f, "#define G7P_CDM_BARRIER_STRONG_WIDE UINT32_C(0x%08x)\n", m->cdm_barrier_strong_wide);
    fprintf(f, "#define G7P_CDM_BARRIER_ORDERING    UINT32_C(0x%08x)\n", m->cdm_barrier_ordering);
    fprintf(f, "#define G7P_CDM_STREAM_TERMINATE    UINT32_C(0x%08x)\n\n", m->cdm_terminate);

    fprintf(f, "struct g7_present_shader_meta {\n"
               "    uint32_t magic;\n"
               "    uint32_t version;\n"
               "    uint64_t params_va;\n"
               "    uint64_t src_va;\n"
               "    uint64_t dst_va;\n"
               "    uint64_t usc_helper_va;\n"
               "    uint64_t usc_code_va;\n"
               "    uint64_t ioto_va;\n"
               "    uint64_t container_va;\n"
               "    uint64_t shader_va;\n"
               "    uint32_t main_bytes;\n"
               "    uint32_t container_bytes;\n"
               "    uint32_t entry_offset;\n"
               "    uint32_t ioto_bytes;\n"
               "    uint32_t nr_gprs;\n"
               "    uint32_t staging_halfs;\n"
               "    uint32_t compiler_d;\n"
               "    uint32_t scratch_size;\n"
               "    uint32_t threadgroup_memory_bytes;\n"
               "    uint32_t agx3b_instrs;\n"
               "    uint32_t local_size[3];\n"
               "    uint32_t launch_template_word0;\n"
               "    uint32_t launch_template_word1;\n"
               "    uint32_t cdm_header_hal200[4];\n"
               "    uint32_t cdm_header_legacy[4];\n"
               "    uint32_t cdm_barrier_strong_wide;\n"
               "    uint32_t cdm_barrier_ordering;\n"
               "    uint32_t cdm_terminate;\n"
               "};\n\n");

    fprintf(f, "struct g7_present_shader_bundle {\n"
               "    struct g7_present_shader_meta meta;\n"
               "    const uint8_t *usc_helper_page;\n"
               "    const uint8_t *usc_code_image;\n"
               "    const uint8_t *ioto_program;\n"
               "    const uint8_t *code_container;\n"
               "    const uint8_t *main_binary;\n"
               "};\n\n");

    write_c_array(f, "g7_present_usc_helper_page_data", usc_helper, G7P_USC_HELPER_SIZE);
    write_c_array(f, "g7_present_usc_code_image_data", usc_code, G7P_USC_CODE_SIZE);
    write_c_array(f, "g7_present_ioto_data", ioto, m->ioto_bytes);
    write_c_array(f, "g7_present_container_data", container, m->container_bytes);
    write_c_array(f, "g7_present_main_data", main_code, m->main_bytes);

    fprintf(f, "static const struct g7_present_shader_bundle g7_present_compiled_bundle = {\n");
    fprintf(f, "    .meta = {\n");
    fprintf(f, "        .magic = G7P_BUNDLE_MAGIC,\n");
    fprintf(f, "        .version = G7P_BUNDLE_VERSION,\n");
    fprintf(f, "        .params_va = G7P_PARAMS_VA,\n");
    fprintf(f, "        .src_va = G7P_SRC_VA,\n");
    fprintf(f, "        .dst_va = G7P_DST_VA,\n");
    fprintf(f, "        .usc_helper_va = G7P_USC_HELPER_VA,\n");
    fprintf(f, "        .usc_code_va = G7P_USC_CODE_VA,\n");
    fprintf(f, "        .ioto_va = UINT64_C(0x%" PRIx64 "),\n", m->ioto_va);
    fprintf(f, "        .container_va = UINT64_C(0x%" PRIx64 "),\n", m->container_va);
    fprintf(f, "        .shader_va = UINT64_C(0x%" PRIx64 "),\n", m->shader_va);
    fprintf(f, "        .main_bytes = %uu,\n", m->main_bytes);
    fprintf(f, "        .container_bytes = %uu,\n", m->container_bytes);
    fprintf(f, "        .entry_offset = %uu,\n", m->entry_offset);
    fprintf(f, "        .ioto_bytes = %uu,\n", m->ioto_bytes);
    fprintf(f, "        .nr_gprs = %uu,\n", m->nr_gprs);
    fprintf(f, "        .staging_halfs = %uu,\n", m->staging_halfs);
    fprintf(f, "        .compiler_d = %uu,\n", m->compiler_d);
    fprintf(f, "        .scratch_size = %uu,\n", m->scratch_size);
    fprintf(f, "        .threadgroup_memory_bytes = %uu,\n", m->local_size_B);
    fprintf(f, "        .agx3b_instrs = %uu,\n", m->agx3b_instrs);
    fprintf(f, "        .local_size = { %uu, %uu, %uu },\n",
            G7P_EXPECTED_LOCAL_X, G7P_EXPECTED_LOCAL_Y, G7P_EXPECTED_LOCAL_Z);
    fprintf(f, "        .launch_template_word0 = UINT32_C(0x%08x),\n", m->launch_template_word0);
    fprintf(f, "        .launch_template_word1 = UINT32_C(0x%08x),\n", m->launch_template_word1);
    fprintf(f, "        .cdm_header_hal200 = {\n"
               "            UINT32_C(0x%08x), UINT32_C(0x%08x),\n"
               "            UINT32_C(0x%08x), UINT32_C(0x%08x)\n"
               "        },\n",
            m->cdm_header_hal200[0], m->cdm_header_hal200[1],
            m->cdm_header_hal200[2], m->cdm_header_hal200[3]);
    fprintf(f, "        .cdm_header_legacy = {\n"
               "            UINT32_C(0x%08x), UINT32_C(0x%08x),\n"
               "            UINT32_C(0x%08x), UINT32_C(0x%08x)\n"
               "        },\n",
            m->cdm_header_legacy[0], m->cdm_header_legacy[1],
            m->cdm_header_legacy[2], m->cdm_header_legacy[3]);
    fprintf(f, "        .cdm_barrier_strong_wide = G7P_CDM_BARRIER_STRONG_WIDE,\n");
    fprintf(f, "        .cdm_barrier_ordering = G7P_CDM_BARRIER_ORDERING,\n");
    fprintf(f, "        .cdm_terminate = G7P_CDM_STREAM_TERMINATE,\n");
    fprintf(f, "    },\n");
    fprintf(f, "    .usc_helper_page = g7_present_usc_helper_page_data,\n");
    fprintf(f, "    .usc_code_image = g7_present_usc_code_image_data,\n");
    fprintf(f, "    .ioto_program = g7_present_ioto_data,\n");
    fprintf(f, "    .code_container = g7_present_container_data,\n");
    fprintf(f, "    .main_binary = g7_present_main_data,\n");
    fprintf(f, "};\n\n#endif /* G7_PRESENT_BUNDLE_H */\n");
    return fclose(f) == 0;
}

int main(int argc, char **argv)
{
    if (argc != 3 && argc != 4) {
        fprintf(stderr, "usage: %s <present.comp.spv> <out_dir> [usc_code_va]\n", argv[0]);
        return 1;
    }
    const char *cs_spv_path = argv[1];
    const char *out_dir = argv[2];
    uint64_t usc_code_va = G7P_USC_CODE_VA_DEF;
    if (argc == 4 && !parse_u64_arg(argv[3], &usc_code_va)) {
        fprintf(stderr, "present_compiler: invalid usc_code_va '%s'\n", argv[3]);
        return 1;
    }
    if ((usc_code_va & (G7P_PAGE_SIZE - 1u)) != 0u ||
        usc_code_va < G7P_USC_HELPER_VA + G7P_USC_HELPER_SIZE + G7P_PAGE_SIZE ||
        usc_code_va > G7P_USC_WINDOW_END - G7P_USC_CODE_SIZE) {
        fprintf(stderr,
                "present_compiler: usc_code_va 0x%" PRIx64
                " must be 16 KiB aligned inside USC window [0x%" PRIx64 ", 0x%" PRIx64 ")\n",
                usc_code_va,
                G7P_USC_HELPER_VA + G7P_USC_HELPER_SIZE + G7P_PAGE_SIZE,
                G7P_USC_WINDOW_END - G7P_USC_CODE_SIZE);
        return 2;
    }

    glsl_type_singleton_init_or_ref();

    /* 1. SPIR-V -> NIR -> validate workgroup geometry -> preprocess -> AGX3B. */
    nir_shader *cs_nir = spirv_compute_to_nir(cs_spv_path);
    if (!cs_nir)
        return 3;

    if (cs_nir->info.workgroup_size_variable ||
        cs_nir->info.workgroup_size[0] != G7P_EXPECTED_LOCAL_X ||
        cs_nir->info.workgroup_size[1] != G7P_EXPECTED_LOCAL_Y ||
        cs_nir->info.workgroup_size[2] != G7P_EXPECTED_LOCAL_Z ||
        cs_nir->info.shared_size != 0u) {
        fprintf(stderr,
                "present_compiler: unexpected compute geometry: var=%u local=%ux%ux%u shared=%u\n",
                cs_nir->info.workgroup_size_variable,
                cs_nir->info.workgroup_size[0],
                cs_nir->info.workgroup_size[1],
                cs_nir->info.workgroup_size[2],
                cs_nir->info.shared_size);
        ralloc_free(cs_nir);
        return 4;
    }

    agx_preprocess_nir_native(cs_nir, AGX_CHIP_G15C);

    struct agx_shader_key cs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = 0u,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
    };
    struct agx_shader_part cs_part = {0};
    if (!agx_compile_shader_nir(cs_nir, &cs_key, &cs_part)) {
        fprintf(stderr, "present_compiler: agx_compile_shader_nir failed for AGX_CHIP_G15C\n");
        ralloc_free(cs_nir);
        return 5;
    }
    ralloc_free(cs_nir);

    if (!cs_part.binary || cs_part.info.main_size == 0 ||
        cs_part.info.main_offset != 0 ||
        cs_part.info.main_size > cs_part.info.binary_size ||
        cs_part.info.has_preamble ||
        cs_part.info.scratch_size != 0 ||
        cs_part.info.agx3_spectpr_scratch_size != 0 ||
        cs_part.info.local_size != 0 ||
        cs_part.info.push_count != 0 ||
        cs_part.info.rodata.size_16 != 0 ||
        cs_part.info.uses_txf ||
        cs_part.info.uses_sampler_heap ||
        cs_part.info.uses_resource_info_query ||
        cs_part.info.uses_ray_traversal ||
        !cs_part.info.agx3_staging_known ||
        cs_part.info.nr_gprs == 0) {
        fprintf(stderr,
                "present_compiler: unsupported compute shader resource shape: "
                "bin=%u main=%u@%u preamble=%u scratch=%u spectpr=%u local=%u "
                "push=%u rodata=%u txf=%u heap=%u rinfo=%u rt=%u staging=%u gprs=%u\n",
                cs_part.info.binary_size, cs_part.info.main_size,
                cs_part.info.main_offset, cs_part.info.has_preamble,
                cs_part.info.scratch_size, cs_part.info.agx3_spectpr_scratch_size,
                cs_part.info.local_size, cs_part.info.push_count,
                cs_part.info.rodata.size_16, cs_part.info.uses_txf,
                cs_part.info.uses_sampler_heap, cs_part.info.uses_resource_info_query,
                cs_part.info.uses_ray_traversal, cs_part.info.agx3_staging_known,
                cs_part.info.nr_gprs);
        free(cs_part.binary);
        return 6;
    }

    /* 2. Build 16 KiB G15C 10-core x 4-cluster USC helper base page + 16 KiB code image. */
    uint8_t usc_helper[G7P_USC_HELPER_SIZE];
    agx3_build_usc_base_page(usc_helper, sizeof(usc_helper),
                             AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER,
                             G15C_NUM_CLUSTERS);

    uint8_t *usc_code = (uint8_t *)calloc(1u, G7P_USC_CODE_SIZE);
    if (!usc_code) {
        free(cs_part.binary);
        return 7;
    }

    size_t container_bytes = 0;
    size_t entry_offset = 0;
    if (!pack_g15c_compute_container(usc_code + G7P_USC_CODE_OFF, G7P_USC_CODE_CAP,
                                     &cs_part, &container_bytes, &entry_offset)) {
        free(usc_code);
        free(cs_part.binary);
        return 8;
    }

    const uint64_t ioto_va = usc_code_va + G7P_USC_IOTO_OFF;
    const uint64_t container_va = usc_code_va + G7P_USC_CODE_OFF;
    const uint64_t shader_va = container_va + entry_offset;
    if ((ioto_va & 63u) != 0u || (shader_va & 63u) != 0u) {
        fprintf(stderr, "present_compiler: misaligned ioto_va=0x%" PRIx64 " or shader_va=0x%" PRIx64 "\n",
                ioto_va, shader_va);
        free(usc_code);
        free(cs_part.binary);
        return 9;
    }

    /* 3. Generate G15C no-resource compute Ioto program + launch template. */
    struct agx3_cdm_direct_template_sources launch_sources = {0};
    if (!agx3_cdm_direct_template_sources_compute(false, false, false, &launch_sources)) {
        fprintf(stderr, "present_compiler: agx3_cdm_direct_template_sources_compute failed\n");
        free(usc_code);
        free(cs_part.binary);
        return 10;
    }

    const uint32_t compiler_d = (uint32_t)cs_part.info.agx3_staging_halfs * 2u;
    const struct agx3_g17p_compute_program_desc prog_desc = {
        .program_va = ioto_va,
        .shader_va = shader_va,
        .uniform_ranges = NULL,
        .uniform_range_count = 0,
        .shader_binary_size = cs_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = cs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = compiler_d,
        .threadgroup_memory_size_B = 0,
        .imageblock_stride_B = 0,
        .launch_sources = launch_sources,
        .ldshdr_f1 = AGX_IOTO_G17P_COMPUTE_LDSHDR_F1_DIRECT_ADD3,
    };
    struct agx3_g17p_compute_program ioto_prog = {0};
    if (!agx3_g17p_compute_program_generate(AGX_CHIP_G15C, &prog_desc, &ioto_prog) ||
        ioto_prog.length != AGX_IOTO_G17P_NO_RESOURCE_PROGRAM_SIZE ||
        ioto_prog.length > G7P_USC_IOTO_CAP ||
        !ioto_prog.launch.g17p_native_compute_live_bound ||
        ioto_prog.launch.launch_template.word1 != 0u) {
        fprintf(stderr,
                "present_compiler: agx3_g17p_compute_program_generate failed (len=%u bound=%u w1=0x%x)\n",
                ioto_prog.length, ioto_prog.launch.g17p_native_compute_live_bound,
                ioto_prog.launch.launch_template.word1);
        free(usc_code);
        free(cs_part.binary);
        return 11;
    }
    memcpy(usc_code + G7P_USC_IOTO_OFF, ioto_prog.bytes, ioto_prog.length);

    /* 4. Pack and round-trip validate HAL200 (J516c 26B123/26C60) and legacy G15 CDM dispatches. */
    const struct agx3_compute_direct_grid sample_grid = {
        .source = AGX3_CDM_DIRECT_GRID_THREADGROUP_COUNTS,
        .size = { 160u, 100u, 1u }, /* 1280x800 example -> global {1280, 800, 1} */
        .local_size = { G7P_EXPECTED_LOCAL_X, G7P_EXPECTED_LOCAL_Y, G7P_EXPECTED_LOCAL_Z },
        .dimensions = 2u,
    };

    struct agx3_compute_program launch_hal200 = ioto_prog.launch;
    launch_hal200.g15_hal200_launch = true;

    uint8_t cdm_hal200_strong[AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE + AGX3_CDM_STREAM_TERMINATE_SIZE];
    struct agx3_compute_dispatch_sink sink_hal200 = {
        .data = cdm_hal200_strong,
        .capacity = AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE,
    };
    if (!agx3_g17p_native_compute_dispatch_append_with_barrier(
            &launch_hal200, &sample_grid, 0x5, &sink_hal200) ||
        sink_hal200.length != AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE ||
        !agx3_cdm_stream_terminate_pack(AGX_CHIP_G15C,
                                        cdm_hal200_strong + AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE)) {
        fprintf(stderr, "present_compiler: HAL200 CDM dispatch pack failed\n");
        free(usc_code);
        free(cs_part.binary);
        return 12;
    }

    uint8_t cdm_hal200_order[AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE];
    struct agx3_compute_dispatch_sink sink_order = {
        .data = cdm_hal200_order,
        .capacity = sizeof(cdm_hal200_order),
    };
    if (!agx3_g17p_native_compute_dispatch_append_with_barrier(
            &launch_hal200, &sample_grid, 0x0, &sink_order) ||
        sink_order.length != sizeof(cdm_hal200_order)) {
        fprintf(stderr, "present_compiler: HAL200 ordering CDM dispatch pack failed\n");
        free(usc_code);
        free(cs_part.binary);
        return 13;
    }

    struct agx3_cdm_launch_info decoded_launch = {0};
    struct agx3_cdm_barrier_info decoded_strong = {0};
    struct agx3_cdm_barrier_info decoded_order = {0};
    if (!agx3_cdm_launch_unpack(AGX_CHIP_G15C, cdm_hal200_strong,
                                AGX3_CDM_LAUNCH_SIZE, &decoded_launch) ||
        decoded_launch.pipeline != ioto_va ||
        decoded_launch.global_size[0] != 1280u ||
        decoded_launch.global_size[1] != 800u ||
        decoded_launch.global_size[2] != 1u ||
        decoded_launch.local_size[0] != G7P_EXPECTED_LOCAL_X ||
        decoded_launch.local_size[1] != G7P_EXPECTED_LOCAL_Y ||
        decoded_launch.local_size[2] != G7P_EXPECTED_LOCAL_Z ||
        !agx3_cdm_barrier_unpack(AGX_CHIP_G15C,
                                 cdm_hal200_strong + AGX3_CDM_LAUNCH_SIZE,
                                 AGX3_CDM_BARRIER_SIZE, &decoded_strong) ||
        decoded_strong.flags != 0x5 || !decoded_strong.wide_visibility ||
        !agx3_cdm_barrier_unpack(AGX_CHIP_G15C,
                                 cdm_hal200_order + AGX3_CDM_LAUNCH_SIZE,
                                 AGX3_CDM_BARRIER_SIZE, &decoded_order) ||
        decoded_order.flags != 0x0 || decoded_order.wide_visibility ||
        !agx3_cdm_stream_terminate_validate(
            AGX_CHIP_G15C,
            cdm_hal200_strong + AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE,
            AGX3_CDM_STREAM_TERMINATE_SIZE)) {
        fprintf(stderr, "present_compiler: HAL200 CDM round-trip verification failed\n");
        free(usc_code);
        free(cs_part.binary);
        return 14;
    }

    struct agx3_compute_program launch_legacy = ioto_prog.launch;
    launch_legacy.g15_hal200_launch = false;
    uint8_t cdm_legacy[AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE];
    struct agx3_compute_dispatch_sink sink_legacy = {
        .data = cdm_legacy,
        .capacity = sizeof(cdm_legacy),
    };
    if (!agx3_g17p_native_compute_dispatch_append_with_barrier(
            &launch_legacy, &sample_grid, 0x5, &sink_legacy) ||
        sink_legacy.length != sizeof(cdm_legacy)) {
        fprintf(stderr, "present_compiler: legacy G15 CDM dispatch pack failed\n");
        free(usc_code);
        free(cs_part.binary);
        return 15;
    }

    /* 5. Disassemble every AGX3B instruction and verify stop + zero padding. */
    unsigned agx3b_instrs = 0;
    if (!disassemble_agx3b(out_dir, "g7_present.agx3b.asm",
                           usc_code + G7P_USC_CODE_OFF + entry_offset,
                           container_bytes - entry_offset,
                           &agx3b_instrs)) {
        free(usc_code);
        free(cs_part.binary);
        return 16;
    }

    /* 6. Emit binaries, header bundle, and JSON metadata on stdout. */
    struct present_meta_out meta = {
        .usc_code_va = usc_code_va,
        .ioto_va = ioto_va,
        .container_va = container_va,
        .shader_va = shader_va,
        .main_bytes = cs_part.info.main_size,
        .container_bytes = (uint32_t)container_bytes,
        .entry_offset = (uint32_t)entry_offset,
        .ioto_bytes = ioto_prog.length,
        .nr_gprs = cs_part.info.nr_gprs,
        .staging_halfs = cs_part.info.agx3_staging_halfs,
        .compiler_d = compiler_d,
        .scratch_size = cs_part.info.scratch_size,
        .local_size_B = cs_part.info.local_size,
        .agx3b_instrs = agx3b_instrs,
        .launch_template_word0 = ioto_prog.launch.launch_template.word0,
        .launch_template_word1 = ioto_prog.launch.launch_template.word1,
        .cdm_barrier_strong_wide = agx_load_le32(cdm_hal200_strong + AGX3_CDM_LAUNCH_SIZE),
        .cdm_barrier_ordering = agx_load_le32(cdm_hal200_order + AGX3_CDM_LAUNCH_SIZE),
        .cdm_terminate = agx_load_le32(cdm_hal200_strong + AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE),
    };
    for (unsigned i = 0; i < 4u; ++i) {
        meta.cdm_header_hal200[i] = agx_load_le32(cdm_hal200_strong + 4u * i);
        meta.cdm_header_legacy[i] = agx_load_le32(cdm_legacy + 4u * i);
    }

    if (!write_binary_file(out_dir, "usc_helper.page", usc_helper, sizeof(usc_helper)) ||
        !write_binary_file(out_dir, "usc_code.bin", usc_code, G7P_USC_CODE_SIZE) ||
        !write_binary_file(out_dir, "g7_present.ioto.bin", ioto_prog.bytes, ioto_prog.length) ||
        !write_binary_file(out_dir, "g7_present.container.bin",
                           usc_code + G7P_USC_CODE_OFF, container_bytes) ||
        !write_binary_file(out_dir, "g7_present.main.bin",
                           (const uint8_t *)cs_part.binary + cs_part.info.main_offset,
                           cs_part.info.main_size) ||
        !write_bundle_header(out_dir, &meta, usc_helper, usc_code,
                             ioto_prog.bytes,
                             usc_code + G7P_USC_CODE_OFF,
                             (const uint8_t *)cs_part.binary + cs_part.info.main_offset)) {
        free(usc_code);
        free(cs_part.binary);
        return 17;
    }

    printf("{\n"
           "  \"chip\": \"G15C\",\n"
           "  \"isa_encoding\": \"AGX3B\",\n"
           "  \"abi\": {\n"
           "    \"params_va\": \"0x%" PRIx64 "\",\n"
           "    \"params_u32_count\": 10,\n"
           "    \"params_bytes\": 40,\n"
           "    \"params_fields\": [\n"
           "      \"srcWidth\", \"srcHeight\", \"srcPitchPixels\",\n"
           "      \"dstWidth\", \"dstHeight\", \"dstPitchPixels\",\n"
           "      \"dstX\", \"dstY\", \"firstDstRow\", \"rowCount\"\n"
           "    ],\n"
           "    \"src_va\": \"0x%" PRIx64 "\",\n"
           "    \"dst_va\": \"0x%" PRIx64 "\",\n"
           "    \"local_size\": [%u, %u, %u],\n"
           "    \"pixel_pack\": \"0xC0000000 | ((xrgb & 0x00FF0000) << 6) | ((xrgb & 0x0000FF00) << 4) | ((xrgb & 0x000000FF) << 2)\"\n"
           "  },\n"
           "  \"memory_map\": {\n"
           "    \"usc_helper_va\": \"0x%" PRIx64 "\",\n"
           "    \"usc_helper_bytes\": %" PRIu64 ",\n"
           "    \"usc_code_va\": \"0x%" PRIx64 "\",\n"
           "    \"usc_code_bytes\": %" PRIu64 ",\n"
           "    \"ioto_offset\": \"0x%04x\",\n"
           "    \"ioto_va\": \"0x%" PRIx64 "\",\n"
           "    \"container_offset\": \"0x%04x\",\n"
           "    \"container_va\": \"0x%" PRIx64 "\",\n"
           "    \"entry_offset_in_container\": \"0x%x\",\n"
           "    \"shader_va\": \"0x%" PRIx64 "\"\n"
           "  },\n"
           "  \"shader\": {\n"
           "    \"main_bytes\": %u,\n"
           "    \"binary_bytes\": %u,\n"
           "    \"container_bytes\": %u,\n"
           "    \"ioto_bytes\": %u,\n"
           "    \"uniform_range_count\": 0,\n"
           "    \"push_count\": %u,\n"
           "    \"rodata_bytes\": %u,\n"
           "    \"nr_gprs\": %u,\n"
           "    \"staging_halfs\": %u,\n"
           "    \"compiler_d\": %u,\n"
           "    \"scratch_size\": %u,\n"
           "    \"threadgroup_memory_bytes\": %u,\n"
           "    \"agx3b_instrs\": %u,\n"
           "    \"has_preamble\": %u,\n"
           "    \"uses_txf\": %u,\n"
           "    \"uses_sampler_heap\": %u,\n"
           "    \"uses_resource_info_query\": %u,\n"
           "    \"uses_ray_traversal\": %u\n"
           "  },\n"
           "  \"cdm_launch\": {\n"
           "    \"g15c_j516c_26b123_uses_hal200_launch\": true,\n"
           "    \"launch_bytes\": %u,\n"
           "    \"dispatch_bytes_with_barrier_and_term\": %u,\n"
           "    \"ldshdr_f1\": \"AGX_IOTO_G17P_COMPUTE_LDSHDR_F1_DIRECT_ADD3\",\n"
           "    \"template_word0\": \"0x%08x\",\n"
           "    \"template_word1\": \"0x%08x\",\n"
           "    \"header_words_hal200_2d\": [\"0x%08x\", \"0x%08x\", \"0x%08x\", \"0x%08x\"],\n"
           "    \"header_words_legacy_g15\": [\"0x%08x\", \"0x%08x\", \"0x%08x\", \"0x%08x\"],\n"
           "    \"note_1d_word0_mask\": \"clear bits 17..19 (& 0xfff1ffff) on HAL200 when global_size[1] < 2 && global_size[2] < 2\",\n"
           "    \"barrier_strong_wide\": \"0x%08x\",\n"
           "    \"barrier_ordering\": \"0x%08x\",\n"
           "    \"stream_terminate\": \"0x%08x\"\n"
           "  }\n"
           "}\n",
           G7P_PARAMS_VA, G7P_SRC_VA, G7P_DST_VA,
           G7P_EXPECTED_LOCAL_X, G7P_EXPECTED_LOCAL_Y, G7P_EXPECTED_LOCAL_Z,
           G7P_USC_HELPER_VA, G7P_USC_HELPER_SIZE,
           usc_code_va, G7P_USC_CODE_SIZE,
           G7P_USC_IOTO_OFF, ioto_va,
           G7P_USC_CODE_OFF, container_va,
           meta.entry_offset, shader_va,
           meta.main_bytes, cs_part.info.binary_size,
           meta.container_bytes, meta.ioto_bytes,
           cs_part.info.push_count, cs_part.info.rodata.size_16 * 2u,
           meta.nr_gprs, meta.staging_halfs, meta.compiler_d,
           meta.scratch_size, meta.local_size_B, meta.agx3b_instrs,
           cs_part.info.has_preamble ? 1u : 0u,
           cs_part.info.uses_txf ? 1u : 0u,
           cs_part.info.uses_sampler_heap ? 1u : 0u,
           cs_part.info.uses_resource_info_query ? 1u : 0u,
           cs_part.info.uses_ray_traversal ? 1u : 0u,
           AGX3_CDM_LAUNCH_SIZE,
           AGX3_G17P_NATIVE_COMPUTE_DISPATCH_SIZE + AGX3_CDM_STREAM_TERMINATE_SIZE,
           meta.launch_template_word0, meta.launch_template_word1,
           meta.cdm_header_hal200[0], meta.cdm_header_hal200[1],
           meta.cdm_header_hal200[2], meta.cdm_header_hal200[3],
           meta.cdm_header_legacy[0], meta.cdm_header_legacy[1],
           meta.cdm_header_legacy[2], meta.cdm_header_legacy[3],
           meta.cdm_barrier_strong_wide, meta.cdm_barrier_ordering,
           meta.cdm_terminate);

    free(usc_code);
    free(cs_part.binary);
    glsl_type_singleton_decref();
    return 0;
}
