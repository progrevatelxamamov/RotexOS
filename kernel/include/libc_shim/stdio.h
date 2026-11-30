#ifndef _ROTEX_LIBC_STDIO_H
#define _ROTEX_LIBC_STDIO_H
#include <rotex/string.h>
#include <rotex/klog.h>
typedef struct __rotex_kfile FILE;
#define stdout ((FILE *)1)
#define stderr ((FILE *)2)
static inline int printf(const char *fmt, ...) { (void)fmt; return 0; }
static inline int fflush(FILE *f) { (void)f; return 0; }
#endif
