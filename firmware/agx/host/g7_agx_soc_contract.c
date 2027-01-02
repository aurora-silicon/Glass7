/* SPDX-License-Identifier: MIT */
/*
 * Multi-SoC AGX hardware descriptor table (15 representative M1-M6 boards)
 * and generic freestanding resource validation contract.
 *
 * Pure validation: zero hardware access, zero floating-point, zero dynamic
 * allocation. Existing g7_agx_j516c_validate_resources() in
 * src/g7_agx_j516c_contract.c remains completely unchanged.
 */

#include <stddef.h>
#include <stdint.h>

#include "g7_agx_socs.h"

#define G7_SOC_PAGE_SIZE      UINT64_C(0x4000)
#define G7_SOC_CARVEOUT_MAX   (UINT64_C(16) << 20)
#define G7_SOC_DRAM_36BIT     UINT64_C(0x800000000)
#define G7_SOC_LIMIT_36BIT    (UINT64_C(1) << 36)
#define G7_SOC_DRAM_42BIT     UINT64_C(0x10000000000)
#define G7_SOC_LIMIT_42BIT    (UINT64_C(1) << 42)

static const struct g7_agx_soc_desc g7_agx_soc_table[] = {
    {
        .slug = "j313",
        .soc_name = "t8103",
        .chip_id = UINT32_C(0x8103),
        .board_id = UINT32_C(0x26),
        .agxw_profile_id = AGXW_PROFILE_J313,
        .backend_kind = G7_AGX_BACKEND_G14,
        .dram_base = UINT64_C(0x800000000),
        .phys_limit = G7_SOC_LIMIT_36BIT,
        .sgx_base = UINT64_C(0x204000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x206400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 4u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 39u,
        .uat_oas_bits = 40u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 8u,
        .min_text_size = UINT64_C(0x50000),
        .min_data_size = UINT64_C(0x9c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j316s",
        .soc_name = "t6000",
        .chip_id = UINT32_C(0x6000),
        .board_id = UINT32_C(0x0a),
        .agxw_profile_id = AGXW_PROFILE_T6000_V27,
        .backend_kind = G7_AGX_BACKEND_G14,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x404000000),
        .sgx_size = UINT64_C(0x100000),
        .asc_base = UINT64_C(0x406400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 4u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 39u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 10u,
        .min_text_size = UINT64_C(0x50000),
        .min_data_size = UINT64_C(0x9c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j316c",
        .soc_name = "t6001",
        .chip_id = UINT32_C(0x6001),
        .board_id = UINT32_C(0x0),
        .agxw_profile_id = AGXW_PROFILE_T6001,
        .backend_kind = G7_AGX_BACKEND_G14,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x404000000),
        .sgx_size = UINT64_C(0x100000),
        .asc_base = UINT64_C(0x406400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 4u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 39u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 10u,
        .min_text_size = UINT64_C(0x50000),
        .min_data_size = UINT64_C(0x9c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j413",
        .soc_name = "t8112",
        .chip_id = UINT32_C(0x8112),
        .board_id = UINT32_C(0x28),
        .agxw_profile_id = AGXW_PROFILE_T8112,
        .backend_kind = G7_AGX_BACKEND_G14,
        .dram_base = UINT64_C(0x800000000),
        .phys_limit = G7_SOC_LIMIT_36BIT,
        .sgx_base = UINT64_C(0x204000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x206400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 4u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 39u,
        .uat_oas_bits = 40u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 8u,
        .min_text_size = UINT64_C(0x50000),
        .min_data_size = UINT64_C(0x9c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j414s",
        .soc_name = "t6020",
        .chip_id = UINT32_C(0x6020),
        .board_id = UINT32_C(0x04),
        .agxw_profile_id = AGXW_PROFILE_T6020,
        .backend_kind = G7_AGX_BACKEND_G14,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x404000000),
        .sgx_size = UINT64_C(0x100000),
        .asc_base = UINT64_C(0x406400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 4u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 39u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 10u,
        .min_text_size = UINT64_C(0x50000),
        .min_data_size = UINT64_C(0x9c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j416c",
        .soc_name = "t6021",
        .chip_id = UINT32_C(0x6021),
        .board_id = UINT32_C(0x0),
        .agxw_profile_id = AGXW_PROFILE_T6021,
        .backend_kind = G7_AGX_BACKEND_G14,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x404000000),
        .sgx_size = UINT64_C(0x100000),
        .asc_base = UINT64_C(0x406400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 4u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 39u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 12u,
        .min_text_size = UINT64_C(0x50000),
        .min_data_size = UINT64_C(0x9c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j504",
        .soc_name = "t8122",
        .chip_id = UINT32_C(0x8122),
        .board_id = UINT32_C(0x0),
        .agxw_profile_id = AGXW_PROFILE_T8122,
        .backend_kind = G7_AGX_BACKEND_G15,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x290000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x292400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 8u,
        .min_text_size = UINT64_C(0x64000),
        .min_data_size = UINT64_C(0xb4000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j514s",
        .soc_name = "t6030",
        .chip_id = UINT32_C(0x6030),
        .board_id = UINT32_C(0x04),
        .agxw_profile_id = AGXW_PROFILE_J514S,
        .backend_kind = G7_AGX_BACKEND_G15,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x290000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x292400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 11u,
        .min_text_size = AGXW_G15C_TEXT_SIZE,
        .min_data_size = AGXW_G15C_DATA_SIZE,
        .min_shared_ro_size = AGXW_G15C_SHARED_RO_SIZE,
    },
    {
        .slug = "j516c",
        .soc_name = "t6031",
        .chip_id = UINT32_C(0x6031),
        .board_id = UINT32_C(0x46),
        .agxw_profile_id = AGXW_PROFILE_J516C,
        .backend_kind = G7_AGX_BACKEND_G15,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x408000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x40a400000),
        .asc_size = UINT64_C(0x6c000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_QUALIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 16u,
        .min_text_size = AGXW_G15C_TEXT_SIZE,
        .min_data_size = AGXW_G15C_DATA_SIZE,
        .min_shared_ro_size = AGXW_G15C_SHARED_RO_SIZE,
    },
    {
        .slug = "j604",
        .soc_name = "t8132",
        .chip_id = UINT32_C(0x8132),
        .board_id = UINT32_C(0x0),
        .agxw_profile_id = AGXW_PROFILE_T8132,
        .backend_kind = G7_AGX_BACKEND_G15,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x300000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x302600000),
        .asc_size = UINT64_C(0x88000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 10u,
        .min_text_size = UINT64_C(0x64000),
        .min_data_size = UINT64_C(0xd0000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j614s",
        .soc_name = "t6040",
        .chip_id = UINT32_C(0x6040),
        .board_id = UINT32_C(0x04),
        .agxw_profile_id = AGXW_PROFILE_T6040,
        .backend_kind = G7_AGX_BACKEND_G16X,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x288000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x28a600000),
        .asc_size = UINT64_C(0x88000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 14u,
        .min_text_size = UINT64_C(0x60000),
        .min_data_size = UINT64_C(0x12c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j616c",
        .soc_name = "t6041",
        .chip_id = UINT32_C(0x6041),
        .board_id = UINT32_C(0x06),
        .agxw_profile_id = AGXW_PROFILE_T6041,
        .backend_kind = G7_AGX_BACKEND_G16X,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x288000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x28a600000),
        .asc_size = UINT64_C(0x88000),
        .asc1_base = UINT64_C(0x0),
        .asc1_size = UINT64_C(0x0),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub0",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 14u,
        .min_text_size = UINT64_C(0x60000),
        .min_data_size = UINT64_C(0x12c000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j813",
        .soc_name = "t8142",
        .chip_id = UINT32_C(0x8142),
        .board_id = UINT32_C(0x24),
        .agxw_profile_id = AGXW_PROFILE_J813,
        .backend_kind = G7_AGX_BACKEND_AGX3_DUAL,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x580000000),
        .sgx_size = UINT64_C(0x1000000),
        .asc_base = UINT64_C(0x582600000),
        .asc_size = UINT64_C(0x88000),
        .asc1_base = UINT64_C(0x582e00000),
        .asc1_size = UINT64_C(0x88000),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 6u,
        .needs_uat_clean = 0u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 10u,
        .min_text_size = UINT64_C(0x60000),
        .min_data_size = UINT64_C(0xc0000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j716c",
        .soc_name = "t6050",
        .chip_id = UINT32_C(0x6050),
        .board_id = UINT32_C(0x0e),
        .agxw_profile_id = AGXW_PROFILE_T6050_C,
        .backend_kind = G7_AGX_BACKEND_AGX3_DUAL,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x2300000000),
        .sgx_size = UINT64_C(0x2000000),
        .asc_base = UINT64_C(0x2302600000),
        .asc_size = UINT64_C(0x88000),
        .asc1_base = UINT64_C(0x2302e00000),
        .asc1_size = UINT64_C(0x88000),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 6u,
        .needs_uat_clean = 1u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 18u,
        .min_text_size = UINT64_C(0x60000),
        .min_data_size = UINT64_C(0xc0000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
    {
        .slug = "j804",
        .soc_name = "t8152",
        .chip_id = UINT32_C(0x8152),
        .board_id = UINT32_C(0x22),
        .agxw_profile_id = AGXW_PROFILE_J804,
        .backend_kind = G7_AGX_BACKEND_G18,
        .dram_base = UINT64_C(0x10000000000),
        .phys_limit = G7_SOC_LIMIT_42BIT,
        .sgx_base = UINT64_C(0x580000000),
        .sgx_size = UINT64_C(0x1000000),
        .asc_base = UINT64_C(0x582600000),
        .asc_size = UINT64_C(0x74000),
        .asc1_base = UINT64_C(0x582e00000),
        .asc1_size = UINT64_C(0x74000),
        .gfx_nub_path = "/arm-io/gfx-asc/iop-gfx-nub",
        .ascwrap_version = 8u,
        .needs_uat_clean = 0u,
        .uat_ias_bits = 42u,
        .uat_oas_bits = 42u,
        .qualification = G7_AGX_QUAL_UNVERIFIED,
        .max_fb_w = 8192u,
        .max_fb_h = 4608u,
        .expected_vcpus = 12u,
        .min_text_size = UINT64_C(0x60000),
        .min_data_size = UINT64_C(0xbc000),
        .min_shared_ro_size = UINT64_C(0x8000),
    },
};

_Static_assert(sizeof(g7_agx_soc_table) / sizeof(g7_agx_soc_table[0]) == 15u,
               "g7_agx_soc_table must cover all 15 representative M1-M6 SoCs");

/* Read-only Render3D v2 Multi-SoC HAL descriptor table covering all 15 M1-M6 chips.
 * Grounded in Aurora Mesa agx_chip.h, agx_zls_pixels.h, agx_vdm_barrier_core.h,
 * agx_ioto_program_core.h, and cmdbuf.xml. */
static const g7_agx_render3d_hal_t g7_agx_render3d_hal_table[] = {
    /* M1 family (G13G/G13X: Gen7 descriptors, AGX2 ISA, 15-bit ZLS, layout=1) */
    { UINT32_C(0x8103),  7u, G7_AGX_ISA_AGX2,  15u, 1u, UINT32_C(0x000), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6000),  7u, G7_AGX_ISA_AGX2,  15u, 1u, UINT32_C(0x000), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6001),  7u, G7_AGX_ISA_AGX2,  15u, 1u, UINT32_C(0x000), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    /* M2 family (G14G/G14X: Gen8 descriptors, AGX2 ISA, 15-bit ZLS, layout=1) */
    { UINT32_C(0x8112),  8u, G7_AGX_ISA_AGX2,  15u, 1u, UINT32_C(0x000), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6020),  8u, G7_AGX_ISA_AGX2,  15u, 1u, UINT32_C(0x000), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6021),  8u, G7_AGX_ISA_AGX2,  15u, 1u, UINT32_C(0x000), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    /* M3 family (G15G/G15S/G15C: Gen9 descriptors, AGX3B ISA, 0x340 lead, 15-bit ZLS, layout=2) */
    { UINT32_C(0x8122),  9u, G7_AGX_ISA_AGX3B, 15u, 2u, UINT32_C(0x340), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6030),  9u, G7_AGX_ISA_AGX3B, 15u, 2u, UINT32_C(0x340), UINT32_C(0x21000960), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6031),  9u, G7_AGX_ISA_AGX3B, 15u, 2u, UINT32_C(0x340), UINT32_C(0x21000960), 1u, {0u, 0u, 0u} },
    /* M4 family (G16G/G16S/G16C/G17P: Gen9 descriptors, AGX3B ISA, 0x340 lead, 15-bit ZLS, layout=2) */
    { UINT32_C(0x8132),  9u, G7_AGX_ISA_AGX3B, 15u, 2u, UINT32_C(0x340), UINT32_C(0x21000960), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6040),  9u, G7_AGX_ISA_AGX3B, 15u, 2u, UINT32_C(0x340), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    { UINT32_C(0x6041),  9u, G7_AGX_ISA_AGX3B, 15u, 2u, UINT32_C(0x340), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    /* M5 family (G17G/G17C: Gen10 descriptors, AGX3C ISA, 0x340 lead, 16-bit ZLS, layout=2) */
    { UINT32_C(0x8142), 10u, G7_AGX_ISA_AGX3C, 16u, 2u, UINT32_C(0x340), UINT32_C(0x21000968), 0u, {0u, 0u, 0u} },
    { UINT32_C(0x6050), 10u, G7_AGX_ISA_AGX3C, 16u, 2u, UINT32_C(0x340), UINT32_C(0x21000968), 1u, {0u, 0u, 0u} },
    /* M6 family (G18G: Gen10 descriptors, AGX3D ISA, 0x340 lead, 16-bit ZLS, layout=2, coherent UAT) */
    { UINT32_C(0x8152), 10u, G7_AGX_ISA_AGX3D, 16u, 2u, UINT32_C(0x340), UINT32_C(0x21000968), 0u, {0u, 0u, 0u} },
};

_Static_assert(sizeof(g7_agx_render3d_hal_table) / sizeof(g7_agx_render3d_hal_table[0]) == 15u,
               "g7_agx_render3d_hal_table must cover all 15 representative M1-M6 SoCs");

const g7_agx_render3d_hal_t *g7_agx_soc_render3d_hal(uint32_t chip_id)
{
    size_t i;

    if (chip_id == 0u)
        return NULL;
    for (i = 0u; i < sizeof(g7_agx_render3d_hal_table) / sizeof(g7_agx_render3d_hal_table[0]); ++i) {
        if (g7_agx_render3d_hal_table[i].chip_id == chip_id)
            return &g7_agx_render3d_hal_table[i];
    }
    return NULL;
}

static int g7_soc_range_overlaps(uint64_t a_base, uint64_t a_size,
                                 uint64_t b_base, uint64_t b_size)
{
    if (a_size == 0u || b_size == 0u)
        return 0;
    if (a_base > UINT64_MAX - a_size || b_base > UINT64_MAX - b_size)
        return 1;
    return (a_base < b_base + b_size) && (b_base < a_base + a_size);
}

size_t g7_agx_soc_count(void)
{
    return sizeof(g7_agx_soc_table) / sizeof(g7_agx_soc_table[0]);
}

const struct g7_agx_soc_desc *g7_agx_soc_at(size_t index)
{
    if (index >= g7_agx_soc_count())
        return NULL;
    return &g7_agx_soc_table[index];
}

const struct g7_agx_soc_desc *g7_agx_soc_lookup(uint32_t chip_id, uint32_t board_id)
{
    const struct g7_agx_soc_desc *wildcard = NULL;
    size_t i;

    if (chip_id == 0u)
        return NULL;

    for (i = 0u; i < g7_agx_soc_count(); ++i) {
        const struct g7_agx_soc_desc *s = &g7_agx_soc_table[i];
        if (s->chip_id != chip_id)
            continue;
        if (board_id == 0u)
            return s;
        if (s->board_id == board_id)
            return s;
        if (s->board_id == 0u && wildcard == NULL)
            wildcard = s;
    }
    return wildcard;
}

int g7_agx_soc_validate_resources(const struct g7_agx_soc_desc *soc,
                                  const struct g7_agx_j516c_resources *res,
                                  g7_agx_ram_overlap_fn ram_overlap,
                                  void *ram_ctx)
{
    const struct agxw_hardware_profile *prof;
    const struct agxw_g17_memory_region *regs[7];
    uint64_t mins[7];
    uint64_t all_base[10];
    uint64_t all_size[10];
    size_t range_count = 0u;
    size_t i, j;

    if (soc == NULL || res == NULL)
        return G7_AGX_ERR_ARGUMENT;
    if (soc->dram_base == 0u || soc->phys_limit <= soc->dram_base ||
        ((soc->dram_base | soc->phys_limit) & (G7_SOC_PAGE_SIZE - 1u)) != 0u)
        return G7_AGX_ERR_ARGUMENT;

    prof = agxw_profile_lookup(soc->agxw_profile_id);
    if (prof == NULL || !agxw_profile_valid(prof))
        return G7_AGX_ERR_IDENTITY;

    if (res->chip_id != soc->chip_id)
        return G7_AGX_ERR_IDENTITY;
    if (soc->board_id != 0u && res->board_id != 0u && res->board_id != soc->board_id)
        return G7_AGX_ERR_IDENTITY;

    if (res->sgx_mmio.base != soc->sgx_base ||
        res->sgx_mmio.size != soc->sgx_size ||
        res->asc_mmio.base != soc->asc_base ||
        res->asc_mmio.size != soc->asc_size)
        return G7_AGX_ERR_MMIO_WINDOW;

    if (((res->sgx_mmio.base | res->sgx_mmio.size |
          res->asc_mmio.base | res->asc_mmio.size) & (G7_SOC_PAGE_SIZE - 1u)) != 0u)
        return G7_AGX_ERR_MMIO_WINDOW;

    all_base[range_count] = res->sgx_mmio.base;
    all_size[range_count] = res->sgx_mmio.size;
    range_count++;
    all_base[range_count] = res->asc_mmio.base;
    all_size[range_count] = res->asc_mmio.size;
    range_count++;
    if (soc->asc1_size != 0u) {
        if (soc->asc1_base == 0u ||
            ((soc->asc1_base | soc->asc1_size) & (G7_SOC_PAGE_SIZE - 1u)) != 0u)
            return G7_AGX_ERR_MMIO_WINDOW;
        all_base[range_count] = soc->asc1_base;
        all_size[range_count] = soc->asc1_size;
        range_count++;
    }

    regs[0] = &res->handoff;
    regs[1] = &res->ttbs;
    regs[2] = &res->pagetables;
    regs[3] = &res->shared_l2;
    regs[4] = &res->gfx_text;
    regs[5] = &res->gfx_data;
    regs[6] = &res->gfx_shared_ro;

    mins[0] = AGXW_G15C_HANDOFF_MIN;
    mins[1] = AGXW_G15C_TTBS_MIN;
    mins[2] = (soc->backend_kind == G7_AGX_BACKEND_AGX3_DUAL ||
               soc->backend_kind == G7_AGX_BACKEND_G18)
                  ? AGXW_G17_PAGETABLES_MIN
                  : AGXW_G15C_PAGETABLES_MIN;
    mins[3] = AGXW_G15C_SHARED_L2_MIN;
    mins[4] = soc->min_text_size;
    mins[5] = soc->min_data_size;
    mins[6] = soc->min_shared_ro_size;

    for (i = 0u; i < 7u; ++i) {
        uint64_t pa = regs[i]->physical;
        uint64_t sz = regs[i]->size;

        if (sz == 0u || ((pa | sz) & (G7_SOC_PAGE_SIZE - 1u)) != 0u)
            return G7_AGX_ERR_CARVEOUT_BOUNDS;
        if (pa < soc->dram_base || pa >= soc->phys_limit || sz > soc->phys_limit - pa)
            return G7_AGX_ERR_CARVEOUT_BOUNDS;
        if (i < 4u) {
            if (regs[i]->cpu == NULL || sz < mins[i] || sz > G7_SOC_CARVEOUT_MAX)
                return G7_AGX_ERR_CARVEOUT_BOUNDS;
        } else if (soc->qualification == G7_AGX_QUAL_QUALIFIED) {
            if (sz != mins[i])
                return G7_AGX_ERR_CARVEOUT_BOUNDS;
        } else {
            if (sz < mins[i] || sz > G7_SOC_CARVEOUT_MAX)
                return G7_AGX_ERR_CARVEOUT_BOUNDS;
        }
        /* Host must never map/write __DATA (index 5) or __SHARED_RO (index 6). */
        if ((i == 5u || i == 6u) && regs[i]->cpu != NULL)
            return G7_AGX_ERR_CARVEOUT_BOUNDS;

        if (ram_overlap != NULL && ram_overlap(ram_ctx, pa, sz) != 0)
            return G7_AGX_ERR_RAM_OVERLAP;

        all_base[range_count] = pa;
        all_size[range_count] = sz;
        range_count++;
    }

    for (i = 0u; i < range_count; ++i) {
        for (j = 0u; j < i; ++j) {
            if (g7_soc_range_overlaps(all_base[i], all_size[i],
                                      all_base[j], all_size[j]))
                return G7_AGX_ERR_CARVEOUT_OVERLAP;
        }
    }

    return G7_AGX_OK;
}
