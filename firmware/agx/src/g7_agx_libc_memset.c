/* SPDX-License-Identifier: MIT */
/* Standalone COFF archive member for memset so lld-link resolves cleanly with
 * or without Mu CompilerIntrinsicsLib in any archive order. */
#include <stddef.h>

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    size_t i;

    for (i = 0u; i < n; i++)
        d[i] = v;
    return dst;
}
