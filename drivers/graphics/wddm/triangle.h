/* SPDX-License-Identifier: MIT
 * Private RAM trial only. All fields are little-endian 32-bit words.
 * xy packs x | (y << 16) in unsigned 1/16-pixel units, including the
 * half-pixel origin difference between D3D9 and the native viewport.
 * No physical addresses, executable bytes or variable lengths. */
#ifndef G7_TRIANGLE_H
#define G7_TRIANGLE_H
#define G7_TRI_ID          0x47375431u
#define G7_TRI_EDGE        128u
#define G7_TRI_WORDS       512u
#define G7_TRI_BASE        0x640u
#define G7_TRI_STATUS      0x644u
#define G7_TRI_REQUEST     0x648u
#define G7_TRI_DONE        0x64cu
#define G7_TRI_COLOR       0x650u
#define G7_TRI_XY          0x654u
#define G7_TRI_READBACK    0x800u
#define G7_TRI_IDLE        1u
#define G7_TRI_PENDING     2u
#define G7_TRI_BUSY        3u
#define G7_TRI_READY       4u
#define G7_TRI_FAULT       5u
#define G7_TRI_MAX_DRAWS   64u
#define G7_TRI_XY_OK(v)    (((v) & 65535u) <= 2048u && ((v) >> 16) <= 2048u)
typedef struct {
    unsigned int magic, color, xy[3], sequence;
    unsigned int mask[G7_TRI_WORDS];
} G7_TRIANGLE;
#endif
