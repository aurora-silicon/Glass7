/* SPDX-License-Identifier: MIT */
/* Standalone COFF archive member for memmove so lld-link resolves cleanly with
 * or without Mu CompilerIntrinsicsLib in any archive order. */
#include <stddef.h>

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    size_t i;

    if (d == s || n == 0u)
        return dst;
    if (d < s || d >= s + n) {
        for (i = 0u; i < n; i++)
            d[i] = s[i];
    } else {
        for (i = n; i > 0u; i--)
            d[i - 1u] = s[i - 1u];
    }
    return dst;
}
