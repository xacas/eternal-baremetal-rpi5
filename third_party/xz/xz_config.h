/* SPDX-License-Identifier: 0BSD */
/*
 * Bare-metal Circle configuration wrapper for XZ Embedded (xz_dec).
 */

#ifndef XZ_CONFIG_H
#define XZ_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XZ_DEC_PREALLOC
#define XZ_DEC_ANY_CHECK

#ifdef __cplusplus
extern "C" {
#endif

void *memcpy(void *dest, const void *src, size_t n);
void *memset(void *s, int c, size_t n);
int memcmp(const void *s1, const void *s2, size_t n);
void *memmove(void *dest, const void *src, size_t n);

void *xz_high_alloc(size_t size);
void xz_high_free(void *ptr);

#ifdef __cplusplus
}
#endif

#include "xz.h"

#define kmalloc(size, flags) xz_high_alloc(size)
#define kfree(ptr)           xz_high_free(ptr)
#define vmalloc(size)        xz_high_alloc(size)
#define vfree(ptr)           xz_high_free(ptr)

#define memeq(a, b, size)    (memcmp((a), (b), (size)) == 0)
#define memzero(buf, size)   memset((buf), 0, (size))

#ifndef min
#define min(x, y)            ((x) < (y) ? (x) : (y))
#endif
#define min_t(type, x, y)    ((type)(x) < (type)(y) ? (type)(x) : (type)(y))

#ifndef __always_inline
#define __always_inline      inline __attribute__((__always_inline__))
#endif

#ifndef fallthrough
#if defined(__GNUC__) && __GNUC__ >= 7
#define fallthrough          __attribute__((__fallthrough__))
#else
#define fallthrough          do {} while (0)
#endif
#endif

static inline uint32_t get_le32(const void *p)
{
	const uint8_t *b = (const uint8_t *)p;
	return (uint32_t)b[0]
	     | ((uint32_t)b[1] << 8)
	     | ((uint32_t)b[2] << 16)
	     | ((uint32_t)b[3] << 24);
}

#endif
