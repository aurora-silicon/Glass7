/* SPDX-License-Identifier: MIT
 * V2 firmware-owned queue. XY stores x | y << 16 in 1/16-pixel units.
 * All offsets are in the private 4 KiB DISPI BAR. No addresses cross it. */
#ifndef G7_TRIANGLE_H
#define G7_TRIANGLE_H
#define G7_TRI_ID          0x47375432u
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
} G7_TRI_COMMAND;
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
