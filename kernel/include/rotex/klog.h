/*
 * RotexOS - Kernel Logging, Ring Buffer, Framebuffer Console & Panic
 */

#ifndef ROTEX_KLOG_H
#define ROTEX_KLOG_H

#include <rotex/types.h>

struct limine_framebuffer;

typedef enum {
    KLOG_EMERG   = 0,
    KLOG_ALERT   = 1,
    KLOG_CRIT    = 2,
    KLOG_ERR     = 3,
    KLOG_WARN    = 4,
    KLOG_NOTICE  = 5,
    KLOG_INFO    = 6,
    KLOG_DEBUG   = 7,
} klog_level_t;

void klog_early_init(void);
bool klog_has_serial(void);
void klog_fb_init(struct limine_framebuffer *fb);
void klog_write_raw(const char *str, size_t len);
void klog_putc(char c);

void klog(klog_level_t level, const char *subsys, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
void kprintf(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

/* Read kernel log buffer (used by Linux syslog syscall / dmesg) */
ssize_t klog_read_buffer(char *dst, size_t max_len);

NORETURN void kpanic(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

#define KASSERT(cond) do { \
    if (unlikely(!(cond))) { \
        kpanic("Assertion failed: %s (%s:%d)", #cond, __FILE__, __LINE__); \
    } \
} while (0)

#endif /* ROTEX_KLOG_H */
