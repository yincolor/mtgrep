#ifndef MTGREP_SIMD_H
#define MTGREP_SIMD_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *ptr;
    size_t len;
} mt_slice;

bool simd_contains(const char *hay, size_t hlen,
                   const char *needle, size_t nlen);
bool simd_contains_ci(const char *hay, size_t hlen,
                      const char *needle, size_t nlen);
const char *simd_find(const char *hay, size_t hlen,
                      const char *needle, size_t nlen, bool ci);
bool simd_eq_ci(const char *a, const char *b, size_t n);
size_t simd_count_byte(const char *p, size_t n, unsigned char byte);
const char *simd_simd_name(void);

#endif
