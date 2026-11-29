#ifndef _ROTEX_LIBC_ERRNO_H
#define _ROTEX_LIBC_ERRNO_H
#include <rotex/types.h>
extern int __rotex_kerrno;
#define errno __rotex_kerrno
#endif
