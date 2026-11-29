/*
 * RotexOS - `lwIP` Compiler & Platform Abstraction (`arch/cc.h`)
 */

#ifndef ROTEX_LWIP_ARCH_CC_H
#define ROTEX_LWIP_ARCH_CC_H

#include <stdint.h>
#include <stddef.h>
#include <inttypes.h>
#include <rotex/string.h>
#include <rotex/klog.h>

#define SSIZE_MAX       0x7FFFFFFFFFFFFFFFLL
#define LWIP_NO_UNISTD_H    1
#define LWIP_NO_STDDEF_H    0
#define LWIP_NO_STDINT_H    0
#define LWIP_NO_INTTYPES_H  0
#define LWIP_NO_LIMITS_H    0
#define LWIP_NO_CTYPE_H     0

#ifndef BYTE_ORDER
#define BYTE_ORDER          LITTLE_ENDIAN
#endif

#define PACK_STRUCT_FIELD(x)    x
#define PACK_STRUCT_STRUCT      __attribute__((packed))
#define PACK_STRUCT_BEGIN
#define PACK_STRUCT_END

uint32_t lwip_rotex_rand(void);
#define LWIP_RAND()             lwip_rotex_rand()

#define LWIP_PLATFORM_DIAG(x)   do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) do { klog(KLOG_WARN, "lwip", "ASSERT: %s", (x)); } while (0)

#endif /* ROTEX_LWIP_ARCH_CC_H */
