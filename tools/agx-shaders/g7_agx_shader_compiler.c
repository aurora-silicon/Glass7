/* SPDX-License-Identifier: MIT */
/*
 * Dynamic Mesa NIR + G15C (T6031 / AGX3B / HAL200) native render shader
 * compiler & physical-compatible packer for translated Direct3D 9 shaders.
 *
 * Referencing firmware/agx/render/g7_render_compiler.c and pinned local
 * Aurora Mesa sources, this tool:
 *   1. Lowers Vulkan 1.2 SPIR-V VS and FS to Mesa NIR, validates both modules
 *      with nir_validate_shader(), and dumps readable pre-AGX and post-AGX NIR.
 *   2. Compiles VS, FS, BG Clear, and EOT Store to real G15C AGX3B executables
 *      (AGX_CHIP_G15C / AGX_ISA_ENCODING_AGX3B), enforcing strict resource
 *      bounds (zero preamble, zero scratch/spectpr, zero texture/sampler heap,
 *      zero FS rodata, zero discard/sample-mask).
 *   3. Generates all 4 G15C Ioto stage programs including dynamic VS/PS D3D9
 *      constant uniform ranges loaded from G7R_DATA_VA + G7S_{VS,PS}_CONST_OFF.
 *   4. Packs the 16 KiB 10-core USC helper base page, 64 KiB USC code/Ioto
 *      image, linked VIT, 28-byte VDM state update, AGX3B disassemblies,
 *      g7_render_bundle.h, and JSON compile metadata.
 */

#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/macros.h"
#include "util/ralloc.h"
#include "util/format/u_format.h"
#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "spirv_info.h"

#include "agx_compile.h"
#include "agx_nir.h"
#include "agx3_graphics_program.h"
#include "disasm.h"
#include "layout.h"
#include "agx_bg_eot_key.h"
#include "agx_bytes.h"
#include "agx_chip.h"
#include "agx_ioto_state_core.h"
#include "agx_pack.h"
#include "agx_tilebuffer.h"
#include "agx_uvs.h"
#include "agx_vdm_state_update_core.h"
#include "agx3_code_container_core.h"

#include "mesa_lead.h"
#include "g7_render.h"
#include "g7_agx_shader_abi.h"

#define G15C_CORES_PER_CLUSTER 10u
#define G15C_NUM_CLUSTERS      4u
#define G7S_MAX_IOTO_RANGES    34u
#define G7S_FS_UNIFORM_CEILING 252u
#define G7S_VS_UNIFORM_CEILING 480u

#ifdef G7_MESA_STANDALONE_NO_LIBAGX
/* Fail-closed stubs for libagx-backed texture/image symbols referenced by
 * agx_compile.c in LLVM-free builds from public Mesa source. */
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr);
nir_alu_type agx_image_store_base_type(const nir_intrinsic_instr *intr)
{
    (void)intr;
    fprintf(stderr,
            "agx-shader-compiler: fatal: image_store unsupported (no libagx)\n");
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
                            "agx-shader-compiler: fatal: textured shader unsupported\n");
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
        fprintf(stderr, "agx-shader-compiler: failed to open SPIR-V %s\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) {
        fclose(f);
        fprintf(stderr, "agx-shader-compiler: invalid SPIR-V size %ld in %s\n", sz, path);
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
        fprintf(stderr, "agx-shader-compiler: failed to open %s for writing\n", path);
        return false;
    }
    if (size > 0 && fwrite(data, 1, size, f) != size) {
        fclose(f);
        return false;
    }
    return fclose(f) == 0;
}

static bool dump_nir_file(const char *dir, const char *name, nir_shader *nir)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "agx-shader-compiler: failed to open %s for NIR dump\n", path);
        return false;
    }
    nir_print_shader(nir, f);
    return fclose(f) == 0;
}

static unsigned count_nir_instrs(nir_shader *nir)
{
    unsigned count = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                (void)instr;
                count++;
            }
        }
    }
    return count;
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
            fprintf(stderr, "agx-shader-compiler: AGX3B disasm failed at +%#zx in %s\n",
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
        fprintf(stderr, "agx-shader-compiler: AGX3B shader %s never reached 0x0000000e stop\n", name);
        return false;
    }
    for (size_t i = offset; i < size; ++i) {
        if (code[i] != 0) {
            fprintf(stderr, "agx-shader-compiler: nonzero byte %02x after stop in %s+%#zx\n",
                    code[i], name, i);
            return false;
        }
    }
    *instr_count_out = count;
    return true;
}

struct push_const_lower_ctx {
    unsigned max_halfs;
    bool error;
};

static bool lower_push_constant_to_preamble(nir_builder *b,
                                            nir_intrinsic_instr *intr,
                                            void *data)
{
    struct push_const_lower_ctx *ctx = (struct push_const_lower_ctx *)data;
    if (intr->intrinsic != nir_intrinsic_load_push_constant)
        return false;
    if (!nir_src_is_const(intr->src[0])) {
        fprintf(stderr, "agx-shader-compiler: non-constant push constant offset unsupported\n");
        ctx->error = true;
        return false;
    }
    unsigned byte_off = nir_intrinsic_base(intr) + nir_src_as_uint(intr->src[0]);
    unsigned byte_len = intr->def.num_components * (intr->def.bit_size / 8u);
    if ((byte_off & 1u) != 0u || (byte_len & 1u) != 0u) {
        fprintf(stderr, "agx-shader-compiler: unaligned push constant load off=%u len=%u\n",
                byte_off, byte_len);
        ctx->error = true;
        return false;
    }
    unsigned start_half = byte_off / 2u;
    unsigned end_half = (byte_off + byte_len) / 2u;
    if (end_half > ctx->max_halfs) {
        fprintf(stderr, "agx-shader-compiler: push constant half %u exceeds budget %u\n",
                end_half, ctx->max_halfs);
        ctx->error = true;
        return false;
    }
    b->cursor = nir_before_instr(&intr->instr);
    nir_def *val = nir_load_preamble(b, intr->def.num_components,
                                     intr->def.bit_size, start_half);
    nir_def_replace(&intr->def, val);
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

static unsigned type_size_vec4(const struct glsl_type *type, bool bindless)
{
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}

static nir_shader *spirv_file_to_nir(const char *path, mesa_shader_stage stage,
                                     unsigned push_budget_halfs)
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
        .min_ssbo_alignment = 16,
        .min_ubo_alignment = 16,
    };

    nir_shader *nir = spirv_to_nir(words, word_count, NULL, stage, "main",
                                   &spirv_opts, &agx_nir_options);
    free(words);
    if (!nir) {
        fprintf(stderr, "agx-shader-compiler: spirv_to_nir failed for %s\n", path);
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
    NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries,
             nir_shader_get_entrypoint(nir), nir_var_shader_out);
    NIR_PASS(_, nir, nir_lower_global_vars_to_local);
    NIR_PASS(_, nir, nir_lower_var_copies);
    NIR_PASS(_, nir, nir_lower_vars_to_ssa);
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
    NIR_PASS(_, nir, nir_lower_io,
             nir_var_shader_in | nir_var_shader_out,
             type_size_vec4,
             nir_lower_io_lower_64bit_to_32 |
             nir_lower_io_use_interpolated_input_intrinsics);

    struct push_const_lower_ctx pctx = {
        .max_halfs = push_budget_halfs,
        .error = false,
    };
    NIR_PASS(_, nir, nir_shader_intrinsics_pass,
             lower_push_constant_to_preamble,
             nir_metadata_control_flow, &pctx);
    if (pctx.error) {
        ralloc_free(nir);
        return NULL;
    }

    nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
    nir_validate_shader(nir, "after spirv_file_to_nir");
    return nir;
}

static bool pack_g15c_code_container(uint8_t *dst, size_t dst_cap,
                                     const struct agx_shader_part *part,
                                     bool fragment,
                                     size_t *container_bytes_out,
                                     size_t *entry_offset_out)
{
    const size_t lead_size = AGX3_CONTAINER_LEAD; /* 0x340 */
    const size_t main_span = MAX2(part->info.main_size, part->info.binary_size);
    const size_t block_size = agx3_code_block_size(main_span);

    if (!part->binary || !block_size || part->info.has_preamble ||
        part->info.main_size == 0 ||
        part->info.main_offset != 0 ||
        part->info.main_size > part->info.binary_size ||
        lead_size + block_size > dst_cap) {
        fprintf(stderr,
                "agx-shader-compiler: invalid code container geometry: "
                "bin=%u main=%u@%u block=%zu cap=%zu\n",
                part->info.binary_size, part->info.main_size,
                part->info.main_offset, block_size, dst_cap);
        return false;
    }

    memset(dst, 0, lead_size + block_size);
    agx3_build_container_lead(dst, AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER);
    if (!agx3_build_code_block(dst + lead_size, block_size,
                               (const uint8_t *)part->binary + part->info.main_offset,
                               part->info.main_size, main_span,
                               NULL, fragment)) {
        fprintf(stderr, "agx-shader-compiler: agx3_build_code_block failed\n");
        return false;
    }

    uint8_t expected_const[AGX3_CONTAINER_CONSTANT_PROGRAM_SIZE];
    agx3_build_container_constant_program(expected_const, fragment, false);
    if (memcmp(dst + lead_size + AGX3_CODE_BLOCK_HEADER_SIZE,
               expected_const, sizeof(expected_const)) != 0) {
        fprintf(stderr,
                "agx-shader-compiler: container constant program mismatch (fragment=%u)\n",
                fragment ? 1u : 0u);
        return false;
    }

    *container_bytes_out = lead_size + block_size;
    *entry_offset_out = lead_size + AGX3_CODE_BLOCK_ENTRY_OFFSET;
    if ((*entry_offset_out & 63u) != 0u) {
        fprintf(stderr, "agx-shader-compiler: unaligned container entry offset %zu\n",
                *entry_offset_out);
        return false;
    }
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

static bool write_bundle_header(const char *dir,
                                const struct g7_render_program_meta *meta,
                                const uint8_t *usc_helper,
                                const uint8_t *usc_code,
                                const uint8_t *vit,
                                const uint8_t *rodata)
{
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/g7_render_bundle.h", dir);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return false;
    FILE *f = fopen(path, "w");
    if (!f)
        return false;

    fprintf(f, "/* Generated by g7_agx_shader_compiler (Mesa AGX AGX_CHIP_G15C). Do not commit. */\n");
    fprintf(f, "#ifndef G7_RENDER_BUNDLE_H\n#define G7_RENDER_BUNDLE_H\n\n");
    fprintf(f, "#include \"g7_render.h\"\n\n");

    write_c_array(f, "g7_render_usc_helper_page_data", usc_helper, G7R_USC_HELPER_SIZE);
    write_c_array(f, "g7_render_usc_code_image_data", usc_code, G7R_USC_CODE_SIZE);
    write_c_array(f, "g7_render_vit_data", vit, meta->vit_bytes);
    write_c_array(f, "g7_render_rodata_data", rodata, meta->rodata_bytes);

    fprintf(f, "static const struct g7_render_program_bundle g7_render_compiled_bundle = {\n");
    fprintf(f, "    .meta = {\n");
    fprintf(f, "        .magic = UINT32_C(0x%08x),\n", meta->magic);
    fprintf(f, "        .version = %uu,\n", meta->version);
    fprintf(f, "        .uvs_size = %uu,\n", meta->uvs_size);
    fprintf(f, "        .uvs_user_size = %uu,\n", meta->uvs_user_size);
    fprintf(f, "        .vs_osel = UINT32_C(0x%08x),\n", meta->vs_osel);
    fprintf(f, "        .counts_32 = UINT32_C(0x%08x),\n", meta->counts_32);
    fprintf(f, "        .counts_16 = UINT32_C(0x%08x),\n", meta->counts_16);
    fprintf(f, "        .fs_cf_bindings = %uu,\n", meta->fs_cf_bindings);
    fprintf(f, "        .fs_reads_z = %uu,\n", meta->fs_reads_z);
    fprintf(f, "        .fs_fragment_control = UINT32_C(0x%08x),\n", meta->fs_fragment_control);
    fprintf(f, "        .fs_early_tests = %uu,\n", meta->fs_early_tests);
    fprintf(f, "        .fs_depth_layout = %uu,\n", meta->fs_depth_layout);
    fprintf(f, "        .fs_disable_tri_merging = %uu,\n", meta->fs_disable_tri_merging);
    fprintf(f, "        .vit_bytes = %uu,\n", meta->vit_bytes);
    fprintf(f, "        .rodata_bytes = %uu,\n", meta->rodata_bytes);
    fprintf(f, "        .vs_ioto_bytes = %uu,\n", meta->vs_ioto_bytes);
    fprintf(f, "        .fs_ioto_bytes = %uu,\n", meta->fs_ioto_bytes);
    fprintf(f, "        .bg_ioto_bytes = %uu,\n", meta->bg_ioto_bytes);
    fprintf(f, "        .eot_ioto_bytes = %uu,\n", meta->eot_ioto_bytes);
    fprintf(f, "        .tile_sample_size_B = %uu,\n", meta->tile_sample_size_B);
    fprintf(f, "        .tile_width_px = %uu,\n", meta->tile_width_px);
    fprintf(f, "        .tile_height_px = %uu,\n", meta->tile_height_px);
    fprintf(f, "        .samples = %uu,\n", meta->samples);
    fprintf(f, "        .bg_rsrc_spec = UINT64_C(0x%016" PRIx64 "),\n", meta->bg_rsrc_spec);
    fprintf(f, "        .eot_rsrc_spec = UINT64_C(0x%016" PRIx64 "),\n", meta->eot_rsrc_spec);
    fprintf(f, "        .vdm_state_words = {\n");
    for (unsigned i = 0; i < 7u; ++i) {
        fprintf(f, "            UINT32_C(0x%08x)%s\n",
                meta->vdm_state_words[i], (i < 6u) ? "," : "");
    }
    fprintf(f, "        },\n");
    fprintf(f, "    },\n");
    fprintf(f, "    .usc_helper_page = g7_render_usc_helper_page_data,\n");
    fprintf(f, "    .usc_code_image = g7_render_usc_code_image_data,\n");
    fprintf(f, "    .vit = g7_render_vit_data,\n");
    fprintf(f, "    .rodata = %s,\n",
            meta->rodata_bytes ? "g7_render_rodata_data" : "NULL");
    fprintf(f, "};\n\n#endif /* G7_RENDER_BUNDLE_H */\n");
    return fclose(f) == 0;
}

static bool parse_u32_hex_or_dec(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long long val;
    if (!s || !*s)
        return false;
    val = strtoull(s, &end, 0);
    if (!end || *end != '\0' || val > UINT32_MAX)
        return false;
    *out = (uint32_t)val;
    return true;
}

/* Build contiguous Ioto uniform ranges for every set bit in const_mask.
 * Registers are packed in ascending index order into uniform halves starting
 * at base_uniform_half (each vec4 = 8 halfs = 16 bytes), while sourcing from
 * data_base_va + reg_idx * 16. */
static bool build_const_uniform_ranges(uint32_t const_mask,
                                       uint16_t base_uniform_half,
                                       uint64_t data_base_va,
                                       unsigned ceiling_halfs,
                                       struct agx3_ioto_uniform_range *ranges,
                                       size_t *range_count,
                                       size_t max_ranges,
                                       unsigned *end_half_out)
{
    uint16_t cur_half = base_uniform_half;
    unsigned k = 0u;
    unsigned count_regs = 0u;

    while (k < G7S_MAX_CONSTS) {
        if ((const_mask & (UINT32_C(1) << k)) == 0u) {
            k++;
            continue;
        }
        unsigned start_k = k;
        while (k < G7S_MAX_CONSTS && (const_mask & (UINT32_C(1) << k)) != 0u)
            k++;
        unsigned run_len = k - start_k;
        count_regs += run_len;
        if (count_regs > G7S_MAX_PACKED_CONSTS) {
            fprintf(stderr, "agx-shader-compiler: too many runtime constants (%u > %u)\n",
                    count_regs, G7S_MAX_PACKED_CONSTS);
            return false;
        }
        unsigned run_halfs = run_len * 8u;
        if (cur_half + run_halfs > ceiling_halfs) {
            fprintf(stderr, "agx-shader-compiler: uniform halfs %u exceed ceiling %u\n",
                    cur_half + run_halfs, ceiling_halfs);
            return false;
        }
        if (*range_count >= max_ranges) {
            fprintf(stderr, "agx-shader-compiler: exceeded max Ioto ranges\n");
            return false;
        }
        ranges[(*range_count)++] = (struct agx3_ioto_uniform_range){
            .start_halfs = cur_half,
            .size_halfs = (uint16_t)run_halfs,
            .address = data_base_va + (uint64_t)start_k * G7S_CONST_SLOT_BYTES,
        };
        cur_half = (uint16_t)(cur_half + run_halfs);
    }

    *end_half_out = cur_half;
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 6) {
        fprintf(stderr,
                "usage: %s <vs.spv> <fs.spv> <vs_const_mask> <ps_const_mask> <out_dir>\n",
                argv[0]);
        return 1;
    }

    const char *vs_spv_path = argv[1];
    const char *fs_spv_path = argv[2];
    uint32_t vs_const_mask = 0u;
    uint32_t ps_const_mask = 0u;
    const char *out_dir = argv[5];

    if (!parse_u32_hex_or_dec(argv[3], &vs_const_mask) ||
        !parse_u32_hex_or_dec(argv[4], &ps_const_mask)) {
        fprintf(stderr, "agx-shader-compiler: invalid const mask argument\n");
        return 1;
    }

    glsl_type_singleton_init_or_ref();

    const enum pipe_format rt0_fmt = PIPE_FORMAT_R8G8B8A8_UNORM;
    struct agx_tilebuffer_layout tib =
        agx_build_tilebuffer_layout_for_imageblock(&rt0_fmt, 1, 1, false,
                                                   64, 32768, 0);
    if (tib.spilled[0] || tib.sample_size_B != 8 || tib.nr_samples != 1 ||
        tib.tile_size != 32 * 32 || agx_tilebuffer_offset_B(&tib, 0) != 0) {
        fprintf(stderr, "agx-shader-compiler: unexpected tilebuffer layout\n");
        return 2;
    }

    const struct agx_ioto_g17p_imageblock imageblock = {
        .sample_size_B = tib.sample_size_B,
        .nr_samples = tib.nr_samples,
        .tile_size_px = tib.tile_size,
    };

    /* Pre-build VS and FS Ioto uniform ranges so reserved_preamble matches exact ABI. */
    struct agx3_ioto_uniform_range vs_ranges[G7S_MAX_IOTO_RANGES];
    size_t vs_range_count = 0u;
    vs_ranges[vs_range_count++] = (struct agx3_ioto_uniform_range){
        .start_halfs = 0u,
        .size_halfs = 4u,
        .address = G7R_DATA_VA + G7R_VS_UNIFORM_OFF,
    };
    unsigned vs_reserved_halfs = 4u;
    if (vs_const_mask != 0u) {
        if (!build_const_uniform_ranges(vs_const_mask, 8u, G7S_VS_CONST_GPU_VA,
                                        G7S_VS_UNIFORM_CEILING, vs_ranges,
                                        &vs_range_count, G7S_MAX_IOTO_RANGES - 1u,
                                        &vs_reserved_halfs)) {
            return 2;
        }
    }

    struct agx3_ioto_uniform_range fs_ranges[G7S_MAX_IOTO_RANGES];
    size_t fs_range_count = 0u;
    unsigned fs_reserved_halfs = 0u;
    if (!build_const_uniform_ranges(ps_const_mask, 0u, G7S_PS_CONST_GPU_VA,
                                    G7S_FS_UNIFORM_CEILING, fs_ranges,
                                    &fs_range_count, G7S_MAX_IOTO_RANGES,
                                    &fs_reserved_halfs)) {
        return 2;
    }

    /* 1. Vertex shader (SPIR-V -> NIR -> dump -> UVS -> AGX3B). */
    nir_shader *vs_nir = spirv_file_to_nir(vs_spv_path, MESA_SHADER_VERTEX,
                                           vs_reserved_halfs);
    if (!vs_nir)
        return 3;
    unsigned vs_nir_instrs = count_nir_instrs(vs_nir);
    if (!dump_nir_file(out_dir, "vs.nir", vs_nir)) {
        ralloc_free(vs_nir);
        return 3;
    }

    agx_preprocess_nir_native(vs_nir, AGX_CHIP_G15C);
    NIR_PASS(_, vs_nir, nir_lower_io_to_scalar, nir_var_shader_out, NULL, NULL);

    /* All translated D3D9 SM 2.0 varyings are smooth perspective-interpolated;
     * mark known_interpolation_qualifiers so agx_nir_lower_uvs inlines exact
     * UVS indices for multi-varying shaders (e.g. oD0 + oT0 + oT1). */
    vs_nir->info.known_interpolation_qualifiers = true;
    vs_nir->info.perspective_varyings = vs_nir->info.outputs_written;
    vs_nir->info.linear_varyings = 0;

    struct agx_unlinked_uvs_layout uvs = {0};
    NIR_PASS(_, vs_nir, agx_nir_lower_uvs, &uvs, false, false, -1);
    nir_validate_shader(vs_nir, "after vs agx_nir_lower_uvs");
    unsigned vs_agx_nir_instrs = count_nir_instrs(vs_nir);
    if (!dump_nir_file(out_dir, "vs.agx.nir", vs_nir)) {
        ralloc_free(vs_nir);
        return 3;
    }

    struct agx_shader_key vs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = (uint16_t)vs_reserved_halfs,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
    };
    struct agx_shader_part vs_part = {0};
    if (!agx_compile_shader_nir(vs_nir, &vs_key, &vs_part)) {
        fprintf(stderr, "agx-shader-compiler: VS agx_compile_shader_nir failed\n");
        ralloc_free(vs_nir);
        return 4;
    }
    ralloc_free(vs_nir);

    if (vs_part.info.has_preamble || vs_part.info.scratch_size ||
        vs_part.info.agx3_spectpr_scratch_size || vs_part.info.local_size ||
        vs_part.info.has_loops || vs_part.info.uses_global_atomics ||
        vs_part.info.uses_sampler_heap || vs_part.info.uses_txf ||
        vs_part.info.uses_resource_info_query || vs_part.info.uses_ray_traversal ||
        !vs_part.info.agx3_staging_known || vs_part.info.nr_gprs == 0 ||
        vs_part.info.rodata.size_16 * 2u > G7R_RODATA_MAX_BYTES) {
        fprintf(stderr,
                "agx-shader-compiler: VS unsupported resource shape: "
                "preamble=%u scratch=%u spectpr=%u loops=%u txf=%u rodata=%u\n",
                vs_part.info.has_preamble, vs_part.info.scratch_size,
                vs_part.info.agx3_spectpr_scratch_size, vs_part.info.has_loops,
                vs_part.info.uses_txf, vs_part.info.rodata.size_16 * 2u);
        return 5;
    }

    /* 2. Fragment shader (SPIR-V -> NIR -> dump -> tilebuffer -> AGX3B). */
    nir_shader *fs_nir = spirv_file_to_nir(fs_spv_path, MESA_SHADER_FRAGMENT,
                                           fs_reserved_halfs);
    if (!fs_nir)
        return 6;
    unsigned fs_nir_instrs = count_nir_instrs(fs_nir);
    if (!dump_nir_file(out_dir, "fs.nir", fs_nir)) {
        ralloc_free(fs_nir);
        return 6;
    }

    agx_preprocess_nir_native(fs_nir, AGX_CHIP_G15C);
    NIR_PASS(_, fs_nir, agx_nir_lower_interpolation, false);

    unsigned bindless_base = 0;
    uint8_t colormasks[8] = {0xf, 0, 0, 0, 0, 0, 0, 0};
    bool translucent = false;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, fs_nir, agx_nir_lower_tilebuffer_with_conversions, &tib,
             colormasks, &bindless_base, NULL, &translucent, false,
             false, false, true, false, false);
#else
    NIR_PASS(_, fs_nir, agx_nir_lower_tilebuffer_with_conversions, &tib,
             colormasks, &bindless_base, NULL, &translucent, false,
             false, false, true, false);
#endif
    NIR_PASS(_, fs_nir, agx_nir_lower_g17p_tile_samples, tib.nr_samples);
    nir_validate_shader(fs_nir, "after fs agx tilebuffer lowering");
    unsigned fs_agx_nir_instrs = count_nir_instrs(fs_nir);
    if (!dump_nir_file(out_dir, "fs.agx.nir", fs_nir)) {
        ralloc_free(fs_nir);
        return 6;
    }

    struct agx_shader_key fs_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = (uint16_t)fs_reserved_halfs,
        .no_preamble = true,
        .has_scratch = false,
        .promote_constants = false,
        .fs = {
            .nr_samples = 1,
        },
    };
    struct agx_shader_part fs_part = {0};
    if (!agx_compile_shader_nir(fs_nir, &fs_key, &fs_part)) {
        fprintf(stderr, "agx-shader-compiler: FS agx_compile_shader_nir failed\n");
        ralloc_free(fs_nir);
        return 7;
    }
    ralloc_free(fs_nir);

    if (fs_part.info.has_preamble || fs_part.info.scratch_size ||
        fs_part.info.agx3_spectpr_scratch_size || fs_part.info.local_size ||
        fs_part.info.has_loops || fs_part.info.uses_global_atomics ||
        fs_part.info.uses_sampler_heap || fs_part.info.uses_txf ||
        fs_part.info.uses_resource_info_query || fs_part.info.uses_ray_traversal ||
        fs_part.info.rodata.size_16 != 0 || !fs_part.info.agx3_staging_known ||
        fs_part.info.nr_gprs == 0 ||
        fs_part.info.reads_tib || fs_part.info.writes_sample_mask ||
        fs_part.info.tag_write_disable) {
        fprintf(stderr,
                "agx-shader-compiler: FS unsupported resource shape: "
                "preamble=%u scratch=%u spectpr=%u loops=%u heap=%u txf=%u "
                "rodata=%u staging=%u tib=%u mask=%u twd=%u\n",
                fs_part.info.has_preamble, fs_part.info.scratch_size,
                fs_part.info.agx3_spectpr_scratch_size, fs_part.info.has_loops,
                fs_part.info.uses_sampler_heap, fs_part.info.uses_txf,
                fs_part.info.rodata.size_16, fs_part.info.agx3_staging_known,
                fs_part.info.reads_tib, fs_part.info.writes_sample_mask,
                fs_part.info.tag_write_disable);
        return 8;
    }

    /* 3. Link VS/FS varyings -> VIT + counts_32/counts_16 + VDM state update. */
    struct agx_varyings_vs linked_vs = {0};
    agx_assign_uvs(&linked_vs, &uvs, 0, 0);

    uint8_t vit[G7R_VIT_MAX_BYTES] = {0};
    unsigned vit_bytes = 0;
    bool gen_prim_id = false;
    if (fs_part.info.varyings.fs.nr_bindings > 0) {
        vit_bytes = AGX_CF_BINDING_HEADER_LENGTH +
                    fs_part.info.varyings.fs.nr_bindings * AGX_CF_BINDING_LENGTH;
        if (vit_bytes > sizeof(vit)) {
            fprintf(stderr, "agx-shader-compiler: VIT size %u exceeds %zu\n",
                    vit_bytes, sizeof(vit));
            return 9;
        }
        agx_link_varyings_vs_fs(vit, &linked_vs, uvs.user_size,
                                &fs_part.info.varyings.fs,
                                0, 0, &gen_prim_id);
        if (gen_prim_id) {
            fprintf(stderr, "agx-shader-compiler: unexpected generate_primitive_id\n");
            return 10;
        }
    }

    const struct agx_g17p_vertex_compile_info vs_ci = {
        .hardware_vertex = true,
        .has_preamble = false,
        .constant_program_allowed = false,
        .preamble_staging_known = false,
        .preamble_staging_halfs = 0,
        .nr_preamble_gprs = 0,
        .preamble_scratch_size = 0,
        .uvs_written = uvs.written,
        .position_off = uvs.group_offs[UVS_POSITION],
        .varyings_off = uvs.group_offs[UVS_VARYINGS],
        .psiz_off = uvs.group_offs[UVS_PSIZ],
        .layer_viewport_off = uvs.group_offs[UVS_LAYER_VIEWPORT],
        .clip_off = uvs.group_offs[UVS_CLIP_DIST],
        .uvs_size = uvs.size,
        .user_size = uvs.user_size,
    };
    struct agx_vdm_state_update_program_info vdm_prog = {0};
    if (!agx_g17p_vertex_program_info(AGX_CHIP_G15C, &vs_ci, &vdm_prog)) {
        fprintf(stderr, "agx-shader-compiler: agx_g17p_vertex_program_info rejected VS UVS\n");
        return 11;
    }

    /* 4. BG Clear shader (matches firmware/agx/render/g7_render_compiler.c). */
    nir_builder bg_b = nir_builder_init_simple_shader(
        MESA_SHADER_FRAGMENT, &agx_nir_options, "g7_bg_clear");
    bg_b.shader->info.fs.untyped_color_outputs = true;
    nir_def *clear_color = nir_load_preamble(&bg_b, 4, 32, 4);
    nir_store_output(&bg_b, clear_color, nir_imm_int(&bg_b, 0),
                     .write_mask = 0xf,
                     .src_type = nir_type_uint32,
                     .io_semantics.location = FRAG_RESULT_DATA0,
                     .io_semantics.num_slots = 1);
    bg_b.shader->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DATA0);

    agx_preprocess_nir(bg_b.shader);
    unsigned bg_bindless = 0;
#if G7_MESA_TIB_X_ALPHA_ONE
    NIR_PASS(_, bg_b.shader, agx_nir_lower_tilebuffer_with_conversions, &tib,
             NULL, &bg_bindless, NULL, NULL, false, false, false, true, false, false);
#else
    NIR_PASS(_, bg_b.shader, agx_nir_lower_tilebuffer_with_conversions, &tib,
             NULL, &bg_bindless, NULL, NULL, false, false, false, true, false);
#endif
    NIR_PASS(_, bg_b.shader, agx_nir_lower_g17p_tile_samples, tib.nr_samples);

    struct agx_shader_key bg_key = {
        .dev = make_g15c_dev_key(),
        .reserved_preamble = AGX3_G17P_RT0_CLEAR_PUSH_HALFS,
        .no_preamble = true,
        .has_scratch = false,
        .fs = {
            .ignore_tib_dependencies = true,
            .background = true,
            .nr_samples = 1,
        },
    };
    struct agx_shader_part bg_part = {0};
    if (!agx_compile_shader_nir(bg_b.shader, &bg_key, &bg_part)) {
        fprintf(stderr, "agx-shader-compiler: BG Clear agx_compile_shader_nir failed\n");
        return 12;
    }
    ralloc_free(bg_b.shader);

    if (!agx3_g17p_rt0_bg_shader_resources_match(AGX3_G17P_RT0_BG_CLEAR,
                                                 bg_part.info.push_count,
                                                 bg_part.info.uses_txf) ||
        bg_part.info.has_preamble || bg_part.info.scratch_size ||
        bg_part.info.agx3_spectpr_scratch_size || bg_part.info.local_size ||
        bg_part.info.uses_sampler_heap || bg_part.info.uses_resource_info_query ||
        bg_part.info.uses_ray_traversal) {
        fprintf(stderr, "agx-shader-compiler: BG Clear resource mismatch\n");
        return 13;
    }

    /* 5. EOT Store shader. */
    nir_builder eot_b = nir_builder_init_simple_shader(
        MESA_SHADER_COMPUTE, &agx_nir_options, "g7_eot_store");
    nir_def *eot_xy = nir_trim_vector(
        &eot_b, nir_load_global_invocation_id(&eot_b, 32), 2);
    nir_image_store_block_agx(
        &eot_b, nir_imm_intN_t(&eot_b, 0, 16), nir_imm_int(&eot_b, 0), eot_xy,
        .format = agx_tilebuffer_physical_format(&tib, 0),
        .image_dim = GLSL_SAMPLER_DIM_2D,
        .image_array = false,
        .explicit_coord = true);

    agx_preprocess_nir(eot_b.shader);
    struct agx_shader_key eot_key = {
        .dev = make_g15c_dev_key(),
        .no_preamble = true,
        .has_scratch = false,
    };
    agx_g17p_configure_rt0_eot_key(rt0_fmt, &eot_key);
    struct agx_shader_part eot_part = {0};
    if (!agx_compile_shader_nir(eot_b.shader, &eot_key, &eot_part)) {
        fprintf(stderr, "agx-shader-compiler: EOT Store agx_compile_shader_nir failed\n");
        return 14;
    }
    ralloc_free(eot_b.shader);

    if (eot_part.info.binary_size != 68 || eot_part.info.nr_gprs != 8 ||
        !eot_part.info.agx3_staging_known || eot_part.info.agx3_staging_halfs != 8 ||
        eot_part.info.has_preamble || eot_part.info.scratch_size ||
        eot_part.info.agx3_spectpr_scratch_size || eot_part.info.local_size ||
        eot_part.info.uses_sampler_heap || eot_part.info.uses_txf ||
        eot_part.info.uses_resource_info_query || eot_part.info.uses_ray_traversal) {
        fprintf(stderr, "agx-shader-compiler: unexpected EOT Store geometry\n");
        return 15;
    }

    /* 6. USC helper base page + 64 KiB USC code/Ioto image. */
    uint8_t usc_helper[G7R_USC_HELPER_SIZE];
    agx3_build_usc_base_page(usc_helper, sizeof(usc_helper),
                             AGX_CHIP_G15C, G15C_CORES_PER_CLUSTER,
                             G15C_NUM_CLUSTERS);

    uint8_t *usc_code = (uint8_t *)calloc(1u, G7R_USC_CODE_SIZE);
    if (!usc_code)
        return 16;

    size_t vs_cbytes = 0, vs_entry = 0;
    size_t fs_cbytes = 0, fs_entry = 0;
    size_t bg_cbytes = 0, bg_entry = 0;
    size_t eot_cbytes = 0, eot_entry = 0;

    if (!pack_g15c_code_container(usc_code + G7R_USC_VS_CODE_OFF, G7R_USC_VS_CODE_CAP,
                                  &vs_part, false, &vs_cbytes, &vs_entry) ||
        !pack_g15c_code_container(usc_code + G7R_USC_FS_CODE_OFF, G7R_USC_FS_CODE_CAP,
                                  &fs_part, true, &fs_cbytes, &fs_entry) ||
        !pack_g15c_code_container(usc_code + G7R_USC_BG_CODE_OFF, G7R_USC_BG_CODE_CAP,
                                  &bg_part, true, &bg_cbytes, &bg_entry) ||
        !pack_g15c_code_container(usc_code + G7R_USC_EOT_CODE_OFF, G7R_USC_EOT_CODE_CAP,
                                  &eot_part, true, &eot_cbytes, &eot_entry))
        return 17;

    uint8_t rodata[G7R_RODATA_MAX_BYTES] = {0};
    uint32_t rodata_bytes = (uint32_t)vs_part.info.rodata.size_16 * 2u;
    if (rodata_bytes > 0) {
        if ((vs_part.info.rodata.base_uniform & 1u) != 0u ||
            (vs_part.info.rodata.size_16 & 1u) != 0u) {
            fprintf(stderr, "agx-shader-compiler: unaligned VS rodata range\n");
            return 17;
        }
        memcpy(rodata, (const uint8_t *)vs_part.binary + vs_part.info.rodata.offset,
               rodata_bytes);
        vs_ranges[vs_range_count++] = (struct agx3_ioto_uniform_range){
            .start_halfs = vs_part.info.rodata.base_uniform,
            .size_halfs = vs_part.info.rodata.size_16,
            .address = G7R_DATA_VA + G7R_RODATA_OFF,
        };
    }

    /* 7. Generate all 4 G15C Ioto stage programs. */
    const struct agx3_g17p_graphics_program_desc vs_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_VS_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_VS_CODE_OFF + vs_entry,
        .uniform_ranges = vs_ranges,
        .uniform_range_count = vs_range_count,
        .shader_binary_size = vs_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = vs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = (uint32_t)vs_part.info.agx3_staging_halfs * 2u,
        .fragment = false,
    };
    struct agx3_g17p_graphics_program vs_ioto = {0};
    if (!agx3_g17p_graphics_program_generate(AGX_CHIP_G15C, &vs_prog_desc, &vs_ioto) ||
        vs_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "agx-shader-compiler: VS Ioto program generation failed (len=%u)\n",
                vs_ioto.length);
        return 18;
    }
    memcpy(usc_code + G7R_USC_VS_IOTO_OFF, vs_ioto.bytes, vs_ioto.length);

    const uint8_t fs_colour_classes =
        fs_part.info.agx3_colour_link.colour_classes
            ? fs_part.info.agx3_colour_link.colour_classes
            : 1u;
    const struct agx3_g17p_graphics_program_desc fs_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_FS_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_FS_CODE_OFF + fs_entry,
        .uniform_ranges = fs_range_count ? fs_ranges : NULL,
        .uniform_range_count = fs_range_count,
        .shader_binary_size = fs_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = fs_part.info.nr_gprs,
        .compiler_d_valid = true,
        .compiler_d = (uint32_t)fs_part.info.agx3_staging_halfs * 2u,
        .fragment = true,
        .writes_sample_mask = false,
        .colour_classes = fs_colour_classes,
        .imageblock = imageblock,
    };
    struct agx3_g17p_graphics_program fs_ioto = {0};
    if (!agx3_g17p_graphics_program_generate(AGX_CHIP_G15C, &fs_prog_desc, &fs_ioto) ||
        fs_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "agx-shader-compiler: FS Ioto program generation failed (len=%u)\n",
                fs_ioto.length);
        return 19;
    }
    memcpy(usc_code + G7R_USC_FS_IOTO_OFF, fs_ioto.bytes, fs_ioto.length);

    const struct agx3_g17p_rt0_bg_program_desc bg_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_BG_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_BG_CODE_OFF + bg_entry,
        .clear_value_va = G7R_DATA_VA + G7R_CLEAR_COLOR_OFF,
        .shader_binary_size = bg_part.info.main_size,
        .scratch_size = 0,
        .nr_gprs = bg_part.info.nr_gprs,
        .staging_halfs = bg_part.info.agx3_staging_halfs,
        .clear_push_halfs = bg_part.info.push_count,
        .staging_known = bg_part.info.agx3_staging_known,
        .op = AGX3_G17P_RT0_BG_CLEAR,
        .imageblock = imageblock,
    };
    struct agx3_g17p_rt0_bg_program bg_ioto = {0};
    uint64_t bg_rsrc_spec = 0;
    if (!agx3_g17p_rt0_bg_program_generate(AGX_CHIP_G15C, &bg_prog_desc, &bg_ioto) ||
        !agx3_g17p_rt0_bg_resource_spec(AGX_CHIP_G15C, AGX3_G17P_RT0_BG_CLEAR,
                                        &bg_rsrc_spec) ||
        bg_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "agx-shader-compiler: BG Clear Ioto program generation failed\n");
        return 20;
    }
    memcpy(usc_code + G7R_USC_BG_IOTO_OFF, bg_ioto.bytes, bg_ioto.length);

    const struct agx3_g17p_rt0_eot_program_desc eot_prog_desc = {
        .program_va = G7R_USC_CODE_VA + G7R_USC_EOT_IOTO_OFF,
        .shader_va = G7R_USC_CODE_VA + G7R_USC_EOT_CODE_OFF + eot_entry,
        .pbe_argument_va = G7R_DATA_VA + G7R_PBE_OFF,
        .imageblock_offset_B = 0,
        .attachment_count = 1,
        .shader_binary_size = eot_part.info.binary_size,
        .scratch_size = 0,
        .nr_gprs = eot_part.info.nr_gprs,
        .staging_halfs = eot_part.info.agx3_staging_halfs,
        .imageblock = imageblock,
    };
    struct agx3_g17p_rt0_eot_program eot_ioto = {0};
    if (!agx3_g17p_rt0_eot_program_generate(AGX_CHIP_G15C, &eot_prog_desc, &eot_ioto) ||
        eot_ioto.length > G7R_USC_IOTO_SLOT_CAP) {
        fprintf(stderr, "agx-shader-compiler: EOT Store Ioto program generation failed\n");
        return 21;
    }
    memcpy(usc_code + G7R_USC_EOT_IOTO_OFF, eot_ioto.bytes, eot_ioto.length);

    /* 8. Pack 28-byte VDM State Update for VS. */
    struct agx_vdm_state_update_draw_info vdm_draw_info = {
        .source_layout = vdm_prog.source_layout,
        .draw_path = AGX_VDM_STATE_UPDATE_DRAW_DIRECT_NONINDEXED,
        .rasterization_enabled = true,
        .raw_provoking_selector = 0,
        .template_info = vdm_prog.template_info,
    };
    vdm_draw_info.template_info.pipeline = G7R_USC_CODE_VA + G7R_USC_VS_IOTO_OFF;
    struct agx_vdm_state_update vdm_state = {0};
    if (!agx_vdm_state_update_draw_pack(AGX_CHIP_G15C, &vdm_draw_info, &vdm_state) ||
        vdm_state.length != 28u) {
        fprintf(stderr, "agx-shader-compiler: agx_vdm_state_update_draw_pack failed\n");
        return 22;
    }

    struct agx_fragment_control_packed fc_packed = {0};
    agx_pack(&fc_packed, FRAGMENT_CONTROL, cfg) {
        cfg.tag_write_disable = fs_part.info.tag_write_disable;
        cfg.disable_tri_merging = fs_part.info.disable_tri_merging;
        cfg.pass_type = AGX_PASS_TYPE_OPAQUE;
    }

    /* 9. Disassemble all 4 AGX3B executables. */
    unsigned vs_instrs = 0, fs_instrs = 0, bg_instrs = 0, eot_instrs = 0;
    if (!disassemble_agx3b(out_dir, "vs.agx3b.asm",
                           usc_code + G7R_USC_VS_CODE_OFF + vs_entry,
                           vs_cbytes - vs_entry, &vs_instrs) ||
        !disassemble_agx3b(out_dir, "fs.agx3b.asm",
                           usc_code + G7R_USC_FS_CODE_OFF + fs_entry,
                           fs_cbytes - fs_entry, &fs_instrs) ||
        !disassemble_agx3b(out_dir, "bg_clear.agx3b.asm",
                           usc_code + G7R_USC_BG_CODE_OFF + bg_entry,
                           bg_cbytes - bg_entry, &bg_instrs) ||
        !disassemble_agx3b(out_dir, "eot_store.agx3b.asm",
                           usc_code + G7R_USC_EOT_CODE_OFF + eot_entry,
                           eot_cbytes - eot_entry, &eot_instrs))
        return 23;

    /* 10. Emit binary artifacts and g7_render_bundle.h. */
    struct g7_render_program_meta meta = {
        .magic = G7R_BUNDLE_MAGIC,
        .version = G7R_BUNDLE_VERSION,
        .uvs_size = uvs.size,
        .uvs_user_size = uvs.user_size,
        .vs_osel = uvs.osel.opaque[0],
        .counts_32 = linked_vs.counts_32.opaque[0],
        .counts_16 = linked_vs.counts_16.opaque[0],
        .fs_cf_bindings = fs_part.info.varyings.fs.nr_bindings,
        .fs_reads_z = fs_part.info.varyings.fs.reads_z ? 1u : 0u,
        .fs_fragment_control = fc_packed.opaque[0],
        .fs_early_tests = fs_part.info.early_fragment_tests ? 1u : 0u,
        .fs_depth_layout = 3u,
        .fs_disable_tri_merging = fs_part.info.needs_quad_derivatives ? 1u : 0u,
        .vit_bytes = vit_bytes,
        .rodata_bytes = rodata_bytes,
        .vs_ioto_bytes = vs_ioto.length,
        .fs_ioto_bytes = fs_ioto.length,
        .bg_ioto_bytes = bg_ioto.length,
        .eot_ioto_bytes = eot_ioto.length,
        .tile_sample_size_B = tib.sample_size_B,
        .tile_width_px = 32u,
        .tile_height_px = 32u,
        .samples = tib.nr_samples,
        .bg_rsrc_spec = bg_rsrc_spec,
        .eot_rsrc_spec = AGX_IOTO_G17P_EOT_RESOURCE_SPEC,
    };
    for (unsigned i = 0; i < 7u; ++i)
        meta.vdm_state_words[i] = agx_load_le32(&vdm_state.bytes[4u * i]);

    if (!write_binary_file(out_dir, "usc_helper.page", usc_helper, sizeof(usc_helper)) ||
        !write_binary_file(out_dir, "usc_code.bin", usc_code, G7R_USC_CODE_SIZE) ||
        !write_binary_file(out_dir, "vit.bin", vit, vit_bytes) ||
        !write_binary_file(out_dir, "rodata.bin", rodata, rodata_bytes) ||
        !write_bundle_header(out_dir, &meta, usc_helper, usc_code, vit, rodata))
        return 24;

    printf("{\n"
           "  \"chip\": \"G15C\",\n"
           "  \"isa_encoding\": \"AGX3B\",\n"
           "  \"meta\": {\n"
           "    \"magic\": %u, \"version\": %u, \"uvs_size\": %u, \"uvs_user_size\": %u,\n"
           "    \"vs_osel\": %u, \"counts_32\": %u, \"counts_16\": %u,\n"
           "    \"fs_cf_bindings\": %u, \"fs_reads_z\": %u, \"fs_fragment_control\": %u,\n"
           "    \"fs_early_tests\": %u, \"fs_depth_layout\": %u, \"fs_disable_tri_merging\": %u,\n"
           "    \"vit_bytes\": %u, \"rodata_bytes\": %u,\n"
           "    \"vs_ioto_bytes\": %u, \"fs_ioto_bytes\": %u, \"bg_ioto_bytes\": %u, \"eot_ioto_bytes\": %u,\n"
           "    \"tile_sample_size_B\": %u, \"tile_width_px\": %u, \"tile_height_px\": %u, \"samples\": %u,\n"
           "    \"bg_rsrc_spec\": %" PRIu64 ", \"eot_rsrc_spec\": %" PRIu64 ",\n"
           "    \"vdm_state_words\": [%u, %u, %u, %u, %u, %u, %u]\n"
           "  },\n"
           "  \"vs\": {\"nir_instrs\": %u, \"agx_nir_instrs\": %u, \"main_bytes\": %u, "
           "\"container_bytes\": %zu, \"entry_va\": \"0x%" PRIx64 "\", \"ioto_va\": \"0x%" PRIx64 "\", "
           "\"ioto_bytes\": %u, \"uniform_ranges\": %zu, \"reserved_halfs\": %u, "
           "\"gprs\": %u, \"staging_halfs\": %u, \"agx3b_instrs\": %u, "
           "\"uvs_size\": %u, \"uvs_user_size\": %u, \"rodata_bytes\": %u},\n"
           "  \"fs\": {\"nir_instrs\": %u, \"agx_nir_instrs\": %u, \"main_bytes\": %u, "
           "\"container_bytes\": %zu, \"entry_va\": \"0x%" PRIx64 "\", \"ioto_va\": \"0x%" PRIx64 "\", "
           "\"ioto_bytes\": %u, \"uniform_ranges\": %zu, \"reserved_halfs\": %u, "
           "\"gprs\": %u, \"staging_halfs\": %u, \"agx3b_instrs\": %u, "
           "\"cf_bindings\": %u, \"vit_bytes\": %u, \"colour_classes\": %u, "
           "\"uses_txf\": %u, \"uses_sampler_heap\": %u},\n"
           "  \"bg_clear\": {\"main_bytes\": %u, \"container_bytes\": %zu, "
           "\"entry_va\": \"0x%" PRIx64 "\", \"ioto_va\": \"0x%" PRIx64 "\", "
           "\"ioto_bytes\": %u, \"gprs\": %u, \"staging_halfs\": %u, "
           "\"agx3b_instrs\": %u, \"push_count\": %u, \"rsrc_spec\": \"0x%" PRIx64 "\"},\n"
           "  \"eot_store\": {\"main_bytes\": %u, \"container_bytes\": %zu, "
           "\"entry_va\": \"0x%" PRIx64 "\", \"ioto_va\": \"0x%" PRIx64 "\", "
           "\"ioto_bytes\": %u, \"gprs\": %u, \"staging_halfs\": %u, "
           "\"agx3b_instrs\": %u, \"rsrc_spec\": \"0x%" PRIx64 "\"},\n"
           "  \"tilebuffer\": {\"format\": \"R8G8B8A8_UNORM\", \"sample_size_B\": %u, "
           "\"tile_px\": [32, 32], \"samples\": %u}\n"
           "}\n",
           meta.magic, meta.version, meta.uvs_size, meta.uvs_user_size,
           meta.vs_osel, meta.counts_32, meta.counts_16,
           meta.fs_cf_bindings, meta.fs_reads_z, meta.fs_fragment_control,
           meta.fs_early_tests, meta.fs_depth_layout, meta.fs_disable_tri_merging,
           meta.vit_bytes, meta.rodata_bytes,
           meta.vs_ioto_bytes, meta.fs_ioto_bytes, meta.bg_ioto_bytes, meta.eot_ioto_bytes,
           meta.tile_sample_size_B, meta.tile_width_px, meta.tile_height_px, meta.samples,
           meta.bg_rsrc_spec, meta.eot_rsrc_spec,
           meta.vdm_state_words[0], meta.vdm_state_words[1], meta.vdm_state_words[2],
           meta.vdm_state_words[3], meta.vdm_state_words[4], meta.vdm_state_words[5],
           meta.vdm_state_words[6],
           vs_nir_instrs, vs_agx_nir_instrs, vs_part.info.main_size, vs_cbytes,
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_VS_CODE_OFF + vs_entry),
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_VS_IOTO_OFF),
           vs_ioto.length, vs_range_count, vs_reserved_halfs,
           vs_part.info.nr_gprs, vs_part.info.agx3_staging_halfs, vs_instrs,
           uvs.size, uvs.user_size, rodata_bytes,
           fs_nir_instrs, fs_agx_nir_instrs, fs_part.info.main_size, fs_cbytes,
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_FS_CODE_OFF + fs_entry),
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_FS_IOTO_OFF),
           fs_ioto.length, fs_range_count, fs_reserved_halfs,
           fs_part.info.nr_gprs, fs_part.info.agx3_staging_halfs, fs_instrs,
           fs_part.info.varyings.fs.nr_bindings, vit_bytes, fs_colour_classes,
           fs_part.info.uses_txf ? 1u : 0u,
           fs_part.info.uses_sampler_heap ? 1u : 0u,
           bg_part.info.main_size, bg_cbytes,
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_BG_CODE_OFF + bg_entry),
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_BG_IOTO_OFF),
           bg_ioto.length, bg_part.info.nr_gprs, bg_part.info.agx3_staging_halfs,
           bg_instrs, bg_part.info.push_count, bg_rsrc_spec,
           eot_part.info.main_size, eot_cbytes,
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_EOT_CODE_OFF + eot_entry),
           (uint64_t)(G7R_USC_CODE_VA + G7R_USC_EOT_IOTO_OFF),
           eot_ioto.length, eot_part.info.nr_gprs, eot_part.info.agx3_staging_halfs,
           eot_instrs, (uint64_t)AGX_IOTO_G17P_EOT_RESOURCE_SPEC,
           tib.sample_size_B, tib.nr_samples);

    free(vs_part.binary);
    free(fs_part.binary);
    free(bg_part.binary);
    free(eot_part.binary);
    free(usc_code);
    glsl_type_singleton_decref();
    return 0;
}
