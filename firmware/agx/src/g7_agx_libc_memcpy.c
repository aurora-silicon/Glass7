/* SPDX-License-Identifier: MIT */
/* Standalone COFF archive member for memcpy so lld-link resolves cleanly with
 * or without Mu CompilerIntrinsicsLib in any archive order. */
#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    size_t i;

    for (i = 0u; i < n; i++)
        d[i] = s[i];
    return dst;
}
