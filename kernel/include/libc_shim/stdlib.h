#ifndef _ROTEX_LIBC_STDLIB_H
#define _ROTEX_LIBC_STDLIB_H
#include <rotex/types.h>
#include <mm/heap.h>

static inline void *malloc(size_t sz) { return kmalloc(sz); }
static inline void *calloc(size_t n, size_t sz) { return kcalloc(n, sz); }
static inline void *realloc(void *p, size_t sz) { return krealloc(p, sz); }
static inline void  free(void *p) { kfree(p); }
static inline int   abs(int x) { return x < 0 ? -x : x; }
static inline int   atoi(const char *s) {
    int sign = 1, val = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '-') { sign = -1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') val = val * 10 + (*s++ - '0');
    return sign * val;
}

static inline void qsort(void *base, size_t nmemb, size_t size,
                         int (*compar)(const void *, const void *)) {
    uint8_t *arr = (uint8_t *)base;
    for (size_t i = 1; i < nmemb; i++) {
        size_t j = i;
        while (j > 0 && compar(arr + (j - 1) * size, arr + j * size) > 0) {
            for (size_t b = 0; b < size; b++) {
                uint8_t tmp = arr[(j - 1) * size + b];
                arr[(j - 1) * size + b] = arr[j * size + b];
                arr[j * size + b] = tmp;
            }
            j--;
        }
    }
}
#endif
