/* Glass7 multi-M-series Apple Silicon board catalog and fail-closed admission.
 *
 * Single header shared across Ring-0 (G7.SYS) and Ring-3 (G7CTL, G7SMC,
 * G7POWER_WMI, G7REPORT, G7GFX, G7DIAG) for Windows Vista SP2, Windows 7 SP1,
 * and Windows 8.1 Update x64.
 *
 * Fail-closed admission contract:
 * - GXP_QUAL_QUALIFIED (J516c 0x6031/0x46) is admitted with fw_flags == 0.
 * - GXP_QUAL_EXPERIMENTAL (live-ADT-known M1-M6 boards) is admitted ONLY when
 *   firmware explicitly sets GXP_FLAG_BRINGUP_OPTIN in GXP1 fields[6].
 * - Unknown (chip, board) tuples and unknown fw_flags bits are ALWAYS refused.
 * - Backward-compatible GxpBridgeBoard(chip, board) and GxpPanelBoard(chip, board)
 *   require GXP_QUAL_QUALIFIED (fw_flags == 0).
 */
#ifndef GLASS7_BOARDS_H
#define GLASS7_BOARDS_H

#ifndef GXP_FLAG_BRINGUP_OPTIN
#define GXP_FLAG_BRINGUP_OPTIN (1u << 0)
#endif

typedef enum {
    GXP_QUAL_UNVERIFIED   = 0,
    GXP_QUAL_EXPERIMENTAL = 1,
    GXP_QUAL_QUALIFIED    = 2
} GXP_QUAL_STATUS;

#define GXP_BOARD_CAP_PANEL    (1u << 0)
#define GXP_BOARD_CAP_BATTERY  (1u << 1)
#define GXP_BOARD_CAP_TRACKPAD (1u << 2)
#define GXP_BOARD_CAP_KBD_BL   (1u << 3)
#define GXP_BOARD_CAP_LAPTOP   (GXP_BOARD_CAP_PANEL | GXP_BOARD_CAP_BATTERY | \
                                GXP_BOARD_CAP_TRACKPAD | GXP_BOARD_CAP_KBD_BL)

typedef struct {
    unsigned long chip;
    unsigned long board;
    const char   *slug;
    unsigned long qual;
    unsigned long fan_count;
    unsigned long gpu_gen;
    unsigned long gpu_variant;
    unsigned long board_caps;
} GXP_BOARD_DESC;

static __inline const GXP_BOARD_DESC *GxpLookupBoard(unsigned long chip, unsigned long board) {
    static const GXP_BOARD_DESC table[] = {
#define GXP_BOARD_ENTRY(c, b, s, q, fans, ggen, gvar, caps) \
        { (c), (b), (s), (unsigned long)(q), (fans), (ggen), (unsigned long)(gvar), (caps) },
#include "gxp_boards_gen.inc"
#undef GXP_BOARD_ENTRY
    };
    unsigned long i;
    unsigned long count = (unsigned long)(sizeof(table) / sizeof(table[0]));
    for (i = 0u; i < count; ++i) {
        if (table[i].chip == chip && table[i].board == board) {
            return &table[i];
        }
    }
    return (const GXP_BOARD_DESC *)0;
}

static __inline int GxpBridgeBoardEx(unsigned long chip, unsigned long board, unsigned long fw_flags) {
    const GXP_BOARD_DESC *d;
    if ((fw_flags & ~(unsigned long)GXP_FLAG_BRINGUP_OPTIN) != 0u) {
        return 0;
    }
    d = GxpLookupBoard(chip, board);
    if (!d) {
        return 0;
    }
    if (d->qual == (unsigned long)GXP_QUAL_QUALIFIED) {
        return 1;
    }
    if (d->qual == (unsigned long)GXP_QUAL_EXPERIMENTAL) {
        return ((fw_flags & (unsigned long)GXP_FLAG_BRINGUP_OPTIN) != 0u) ? 1 : 0;
    }
    return 0;
}

static __inline int GxpPanelBoardEx(unsigned long chip, unsigned long board, unsigned long fw_flags) {
    const GXP_BOARD_DESC *d;
    if (!GxpBridgeBoardEx(chip, board, fw_flags)) {
        return 0;
    }
    d = GxpLookupBoard(chip, board);
    return (d && (d->board_caps & (unsigned long)GXP_BOARD_CAP_PANEL) != 0u) ? 1 : 0;
}

static __inline int GxpBridgeBoard(unsigned long chip, unsigned long board) {
    return GxpBridgeBoardEx(chip, board, 0u);
}

static __inline int GxpPanelBoard(unsigned long chip, unsigned long board) {
    return GxpPanelBoardEx(chip, board, 0u);
}

static __inline const char *GxpQualName(unsigned long qual) {
    if (qual == (unsigned long)GXP_QUAL_QUALIFIED) {
        return "qualified";
    }
    if (qual == (unsigned long)GXP_QUAL_EXPERIMENTAL) {
        return "experimental";
    }
    return "unverified";
}

#endif /* GLASS7_BOARDS_H */
