/*
 * RotexOS - Dual Serial (COM1 + Debugcon) & Flanterm Framebuffer Kernel Logger
 *
 * Thread-safe, SMP-safe ring buffer (`dmesg`) with ANSI color-coded console output.
 */

#include <rotex/klog.h>
#include <rotex/string.h>
#include <rotex/sync.h>
#include <arch/x86_64/cpu.h>
#include <arch/x86_64/apic.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/smp.h>
#include <limine.h>
#include <flanterm.h>
#include <flanterm_backends/fb.h>

#define COM1_PORT       0x3F8
#define DEBUGCON_PORT   0xE9
#define KLOG_RING_SIZE  (128 * 1024)

static spinlock_t g_klog_lock = SPINLOCK_INIT;
static bool g_serial_ready = false;
static struct flanterm_context *g_ft_ctx = NULL;

static char   g_klog_ring[KLOG_RING_SIZE];
static size_t g_klog_write_idx = 0;
static size_t g_klog_total_len = 0;

static void serial_putc(char c) {
    /* QEMU / Bochs debugcon port for instant zero-latency trace */
    outb(DEBUGCON_PORT, (uint8_t)c);

    if (!g_serial_ready) return;
    for (int tries = 0; tries < 10000; tries++) {
        if (inb(COM1_PORT + 5) & 0x20) {
            outb(COM1_PORT, (uint8_t)c);
            return;
        }
    }
}

void klog_early_init(void) {
    /* Probe if a real 16550A UART exists at 0x3F8 (modern PCs without COM1 read 0xFF) */
    if (inb(COM1_PORT + 5) == 0xFF && inb(COM1_PORT + 6) == 0xFF) {
        g_serial_ready = false;
        return;
    }

    /* Scratchpad register (offset +7) R/W hardware verification */
    outb(COM1_PORT + 7, 0x5A);
    if (inb(COM1_PORT + 7) != 0x5A) {
        g_serial_ready = false;
        return;
    }
    outb(COM1_PORT + 7, 0xA5);
    if (inb(COM1_PORT + 7) != 0xA5) {
        g_serial_ready = false;
        return;
    }

    outb(COM1_PORT + 1, 0x00); /* Disable UART interrupts */
    outb(COM1_PORT + 3, 0x80); /* Enable DLAB */
    outb(COM1_PORT + 0, 0x01); /* 115200 baud (divisor 1) */
    outb(COM1_PORT + 1, 0x00);
    outb(COM1_PORT + 3, 0x03); /* 8 bits, no parity, one stop bit */
    outb(COM1_PORT + 2, 0xC7); /* Enable FIFO, clear, 14-byte threshold */
    outb(COM1_PORT + 4, 0x0B); /* IRQs enabled, RTS/DSR set */

    if (inb(COM1_PORT + 5) == 0xFF) {
        g_serial_ready = false;
        return;
    }
    g_serial_ready = true;
}

bool klog_has_serial(void) {
    return g_serial_ready;
}

void klog_fb_init(struct limine_framebuffer *fb) {
    if (!fb || !fb->address || fb->bpp != 32) {
        return;
    }

    uint32_t default_bg = 0x0D1117;
    uint32_t default_fg = 0xE6EDF3;

    g_ft_ctx = flanterm_fb_init(
        NULL, NULL,
        (uint32_t *)fb->address,
        fb->width, fb->height, fb->pitch,
        fb->red_mask_size, fb->red_mask_shift,
        fb->green_mask_size, fb->green_mask_shift,
        fb->blue_mask_size, fb->blue_mask_shift,
        NULL,
        NULL, NULL,
        &default_bg, &default_fg,
        NULL, NULL,
        NULL, 0, 0, 1,
        0, 0,
        8,
        FLANTERM_FB_ROTATE_0,
        true
    );
}

static void klog_emit_locked(const char *str, size_t len) {
    for (size_t i = 0; i < len; i++) {
        char c = str[i];
        if (c == '\n') {
            serial_putc('\r');
        }
        serial_putc(c);

        g_klog_ring[g_klog_write_idx] = c;
        g_klog_write_idx = (g_klog_write_idx + 1) % KLOG_RING_SIZE;
        if (g_klog_total_len < KLOG_RING_SIZE) {
            g_klog_total_len++;
        }
    }

    if (g_ft_ctx) {
        /* Translate '\n' -> "\r\n" (POSIX ONLCR) for VT100 flanterm so X resets to 0! */
        size_t chunk_start = 0;
        for (size_t i = 0; i < len; i++) {
            if (str[i] == '\n') {
                if (i > chunk_start) {
                    flanterm_write(g_ft_ctx, str + chunk_start, i - chunk_start);
                }
                flanterm_write(g_ft_ctx, "\r\n", 2);
                chunk_start = i + 1;
            }
        }
        if (chunk_start < len) {
            flanterm_write(g_ft_ctx, str + chunk_start, len - chunk_start);
        }
    }
}

void klog_write_raw(const char *str, size_t len) {
    uint64_t flags = spin_lock_irqsave(&g_klog_lock);
    klog_emit_locked(str, len);
    spin_unlock_irqrestore(&g_klog_lock, flags);
}

void klog_putc(char c) {
    klog_write_raw(&c, 1);
}

static const char *level_color(klog_level_t lvl) {
    switch (lvl) {
        case KLOG_EMERG:
        case KLOG_ALERT:
        case KLOG_CRIT:
        case KLOG_ERR:    return "\033[1;31m"; /* Bright Red */
        case KLOG_WARN:   return "\033[1;33m"; /* Bright Yellow */
        case KLOG_NOTICE: return "\033[1;36m"; /* Bright Cyan */
        case KLOG_INFO:   return "\033[1;32m"; /* Bright Green */
        default:          return "\033[0;37m"; /* Gray */
    }
}

void klog(klog_level_t level, const char *subsys, const char *fmt, ...) {
    char msg[512];
    char line[640];

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    uint64_t ns = time_nanoseconds_since_boot();
    uint64_t sec = ns / 1000000000ULL;
    uint64_t msec = (ns / 1000000ULL) % 1000ULL;

    int len = snprintf(line, sizeof(line),
                       "\033[0;90m[%4llu.%03llu]\033[0m %s%-10s\033[0m %s\n",
                       (unsigned long long)sec,
                       (unsigned long long)msec,
                       level_color(level),
                       subsys ? subsys : "kernel",
                       msg);
    if (len > 0) {
        size_t out_len = ((size_t)len < sizeof(line)) ? (size_t)len : (sizeof(line) - 1);
        klog_write_raw(line, out_len);
    }
}

void kprintf(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len > 0) {
        size_t out_len = ((size_t)len < sizeof(buf)) ? (size_t)len : (sizeof(buf) - 1);
        klog_write_raw(buf, out_len);
    }
}

ssize_t klog_read_buffer(char *dst, size_t max_len) {
    if (!dst || max_len == 0) return 0;
    uint64_t flags = spin_lock_irqsave(&g_klog_lock);
    size_t to_copy = MIN(max_len, g_klog_total_len);
    size_t start = (g_klog_total_len < KLOG_RING_SIZE)
                 ? 0
                 : g_klog_write_idx;
    for (size_t i = 0; i < to_copy; i++) {
        dst[i] = g_klog_ring[(start + i) % KLOG_RING_SIZE];
    }
    spin_unlock_irqrestore(&g_klog_lock, flags);
    return (ssize_t)to_copy;
}

static volatile uint32_t g_in_panic = 0;

NORETURN void kpanic(const char *fmt, ...) {
    __asm__ volatile("cli");

    /* Ensure only ONE CPU prints the panic banner and halts all sibling cores! */
    if (__atomic_exchange_n(&g_in_panic, 1U, __ATOMIC_ACQ_REL) != 0) {
        for (;;) {
            __asm__ volatile("cli; hlt");
        }
    }

    if (smp_online_cpu_count() > 1) {
        lapic_broadcast_ipi(IRQ_IPI_PANIC, false);
    }

    /* Acquire or bypass lock now that all sibling CPUs are halted */
    (void)spin_trylock(&g_klog_lock);

    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    char banner[768];
    int len = snprintf(banner, sizeof(banner),
                       "\n\033[1;41;37m === ROTEX OS KERNEL PANIC === \033[0m\n"
                       "\033[1;31mReason:\033[0m %s\n"
                       "System halted.\n",
                       msg);
    if (len > 0) {
        klog_emit_locked(banner, MIN((size_t)len, sizeof(banner) - 1));
    }

    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}
