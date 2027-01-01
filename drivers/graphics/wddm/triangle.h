/* SPDX-License-Identifier: MIT
 * V3 firmware-owned queue. XY stores x | y << 16 in 1/16-pixel units
 * for flat draws. The SM2 program takes untransformed clip coordinates
 * encoded as (coord + 1) * 1024 and two RGB triplets in units of 1/256.
 * It has fixed z=0, w=1, A=1, positive XY scale up to one and PS bias A=0.
 * All offsets are in the private 4 KiB DISPI BAR. No addresses cross it. */
#ifndef G7_TRIANGLE_H
#define G7_TRIANGLE_H
#define G7_TRI_ID          0x47375433u
#define G7_TRI_EDGE        128u
#define G7_TRI_WORDS       512u
#define G7_TRI_BASE        0x640u
#define G7_TRI_STATUS      0x644u
#define G7_TRI_REQUEST     0x648u
#define G7_TRI_DONE        0x64cu
#define G7_TRI_COLOR       0x650u
#define G7_TRI_COUNT       0x654u
#define G7_TRI_SELECT      0x658u
#define G7_TRI_RELEASE     0x65cu
#define G7_TRI_AVAILABLE   0x660u
#define G7_TRI_PROGRAM     0x664u
#define G7_TRI_DIFFUSE     0x668u
#define G7_TRI_ADD         0x66cu
#define G7_TRI_SM2         1u
/* The original program ID implies 1/2 on both axes. An extended ID
 * packs two independent scales in units of 1/256, biased by -1.
 * Query separately so either direction of version skew fails closed. */
#define G7_TRI_SCALE_CAP   0x670u
#define G7_TRI_SCALED      0x10000u
#define G7_TRI_SCALE_ID(x,y) (G7_TRI_SCALED | ((x) - 1u) | (((y) - 1u) << 8))
#define G7_TRI_SCALE_X(p) ((p) == G7_TRI_SM2 ? 128u : (((p) & 255u) + 1u))
#define G7_TRI_SCALE_Y(p) ((p) == G7_TRI_SM2 ? 128u : ((((p) >> 8) & 255u) + 1u))
#define G7_TRI_XY          0x680u
#define G7_TRI_PRESENT     0x740u
#define G7_TRI_READBACK    0x800u
#define G7_TRI_IDLE        1u
#define G7_TRI_PENDING     2u
#define G7_TRI_BUSY        3u
#define G7_TRI_READY       4u
#define G7_TRI_FAULT       5u
/* Keep aggregate command and diagnostic log sizes bounded independently. */
#define G7_TRI_MAX_DRAWS   4096u
#define G7_TRI_MAX_FENCES  192u
#define G7_TRI_BATCH       16u
#define G7_TRI_SLOTS       4u
#define G7_TRI_SLOT(seq)   (((seq) - 1u) % G7_TRI_SLOTS)
#define G7_TRI_XY_OK(v)    (((v) & 65535u) <= 2048u && ((v) >> 16) <= 2048u)
typedef struct {
    unsigned int magic, color, count, sequence, xy[3 * G7_TRI_BATCH];
    unsigned int program, diffuse, add;
} G7_TRI_COMMAND;
/* Receipt for the raw, ordered vertex stream after command validation.
 * Keep this independent of the GPU output mask and its checksum. */
static inline unsigned int g7_tri_input_hash(const G7_TRI_COMMAND *cmd)
{
    unsigned int h = 2166136261u;
    for (unsigned int i = 0; i < 3u * cmd->count; ++i)
        h = (h ^ cmd->xy[i]) * 16777619u;
    return h;
}
#define G7_TRI_PROGRAM_OK(c) \
    (((c)->program == G7_TRI_SM2 || ((c)->program >> 16) == 1u) ? (((c)->diffuse | (c)->add) >> 24) == 0u : \
     ((c)->program | (c)->diffuse | (c)->add) == 0u)
typedef struct {
    G7_TRI_COMMAND cmd;
    unsigned int mask[G7_TRI_WORDS];
} G7_TRIANGLE;
typedef struct {
    G7_TRI_COMMAND staging;
    G7_TRIANGLE slots[G7_TRI_SLOTS];
    unsigned int present[G7_TRI_SLOTS][G7_TRI_WORDS / 32u];
    unsigned int submitted, retired, selected, primitives, peak;
} G7_TRI_QUEUE;
#endif
