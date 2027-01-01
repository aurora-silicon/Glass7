/* Verified Apple Silicon M1-M6 board catalog derived from adt-collection/live/.
 *
 * Each entry has been verified against live iBoot/mBoot ADT dumps for exact
 * (chip-id, board-id), target-type slug, GPU generation/variant, fan topology,
 * and laptop vs. desktop hardware capabilities:
 *   GXP_BOARD_ENTRY(chip, board, slug, qual, fan_count, gpu_gen, gpu_variant, board_caps)
 *
 * Fail-closed admission policy:
 * - Only J516c (0x6031 / 0x46) is GXP_QUAL_QUALIFIED and admitted by default.
 * - All other live-ADT-verified boards are GXP_QUAL_EXPERIMENTAL and admitted
 *   only when AuroraCsm explicitly sets GXP_FLAG_BRINGUP_OPTIN in GXP1 fields[6].
 * - Unknown (chip, board) tuples are never admitted even with bring-up opt-in.
 */

/* Qualified hardware target (first Glass7 target: MacBook Pro 16" M3 Max) */
GXP_BOARD_ENTRY(0x6031u, 0x46u, "j516c", GXP_QUAL_QUALIFIED,    2u, 15u, 'C', GXP_BOARD_CAP_LAPTOP)

/* M1 family (t8103 G13G / t6000 G13S) */
GXP_BOARD_ENTRY(0x8103u, 0x26u, "j313",  GXP_QUAL_EXPERIMENTAL, 0u, 13u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x8103u, 0x22u, "j274",  GXP_QUAL_EXPERIMENTAL, 1u, 13u, 'G', 0u)
GXP_BOARD_ENTRY(0x6000u, 0x0au, "j316s", GXP_QUAL_EXPERIMENTAL, 2u, 13u, 'S', GXP_BOARD_CAP_LAPTOP)

/* M2 family (t8112 G14G / t6020 G14S) */
GXP_BOARD_ENTRY(0x8112u, 0x28u, "j413",  GXP_QUAL_EXPERIMENTAL, 0u, 14u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x8112u, 0x24u, "j473",  GXP_QUAL_EXPERIMENTAL, 1u, 14u, 'G', 0u)
GXP_BOARD_ENTRY(0x6020u, 0x04u, "j414s", GXP_QUAL_EXPERIMENTAL, 2u, 14u, 'S', GXP_BOARD_CAP_LAPTOP)

/* M3 family (t8122 G15G / t6030 G15S; j516c t6031 G15C above) */
GXP_BOARD_ENTRY(0x8122u, 0x32u, "j615",  GXP_QUAL_EXPERIMENTAL, 0u, 15u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x6030u, 0x04u, "j514s", GXP_QUAL_EXPERIMENTAL, 2u, 15u, 'S', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x6030u, 0x06u, "j516s", GXP_QUAL_EXPERIMENTAL, 2u, 15u, 'S', GXP_BOARD_CAP_LAPTOP)

/* M4 family (t8132 G16G / t6040 G16S / t6041 G16C) */
GXP_BOARD_ENTRY(0x8132u, 0x2cu, "j713",  GXP_QUAL_EXPERIMENTAL, 0u, 16u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x8132u, 0x2au, "j773g", GXP_QUAL_EXPERIMENTAL, 1u, 16u, 'G', 0u)
GXP_BOARD_ENTRY(0x6040u, 0x04u, "j614s", GXP_QUAL_EXPERIMENTAL, 2u, 16u, 'S', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x6040u, 0x06u, "j616s", GXP_QUAL_EXPERIMENTAL, 2u, 16u, 'S', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x6040u, 0x02u, "j773s", GXP_QUAL_EXPERIMENTAL, 1u, 16u, 'S', 0u)
GXP_BOARD_ENTRY(0x6041u, 0x06u, "j616c", GXP_QUAL_EXPERIMENTAL, 2u, 16u, 'C', GXP_BOARD_CAP_LAPTOP)

/* M5 family (t8142 G17G / t6050 G17S, G17C) */
GXP_BOARD_ENTRY(0x8142u, 0x24u, "j813",  GXP_QUAL_EXPERIMENTAL, 0u, 17u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x8142u, 0x26u, "j815",  GXP_QUAL_EXPERIMENTAL, 0u, 17u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x6050u, 0x08u, "j714s", GXP_QUAL_EXPERIMENTAL, 2u, 17u, 'S', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x6050u, 0x0eu, "j716c", GXP_QUAL_EXPERIMENTAL, 2u, 17u, 'C', GXP_BOARD_CAP_LAPTOP)

/* M6 family (t8152 G18G) */
GXP_BOARD_ENTRY(0x8152u, 0x22u, "j804",  GXP_QUAL_EXPERIMENTAL, 0u, 18u, 'G', GXP_BOARD_CAP_LAPTOP)
GXP_BOARD_ENTRY(0x8152u, 0x24u, "j873g", GXP_QUAL_EXPERIMENTAL, 1u, 18u, 'G', 0u)
