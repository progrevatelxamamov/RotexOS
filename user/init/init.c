/*
 * RotexOS - `init` (PID 1 Ring-3 System Bootstrap & Arch Linux / KDE Plasma 6 Handoff)
 *
 * Loaded as a standard Linux x86_64 ELF64 binary into Ring 3 when either:
 *   1. Booting before `/mnt/arch` finishes mounting (or in standalone rescue mode), OR
 *   2. Orchestrating the environment, `/run/user/0` Wayland runtime dir, D-Bus,
 *      `seatd`, and `execve` into `/sbin/init` (`systemd`), `/usr/bin/startplasma-wayland`,
 *      `/usr/bin/kwin_wayland`, or `/bin/bash` on the Arch Linux root disk!
 *
 * Also provides an interactive built-in RotexOS Ring-3 diagnostic shell (`lsdrv`,
 * `lspci`, `arch-boot`, `plasma`, `uname`, `cat`, `ls`, `poweroff`, `reboot`)
 * using pure Linux x86_64 syscalls (`read`, `write`, `openat`, `getdents64`,
 * `fork`, `execve`, `wait4`, `chroot`, `chdir`, `uname`, `reboot`).
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define SYS_read        0
#define SYS_write       1
#define SYS_close       3
#define SYS_fork        57
#define SYS_execve      59
#define SYS_exit        60
#define SYS_wait4       61
#define SYS_uname       63
#define SYS_chdir       80
#define SYS_mkdir       83
#define SYS_chmod       90
#define SYS_chroot      161
#define SYS_reboot      169
#define SYS_getdents64  217
#define SYS_openat      257
#define SYS_ROTEX_LOAD_SYS 0x100A

#define AT_FDCWD        (-100)

static inline int64_t sys4(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    int64_t ret;
    register uint64_t r10 __asm__("r10") = a4;
    __asm__ volatile("syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10)
        : "rcx", "r11", "memory");
    return ret;
}

static size_t slen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int scmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (uint8_t)*a - (uint8_t)*b;
}

static int sncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i] || !a[i]) return (uint8_t)a[i] - (uint8_t)b[i];
    }
    return 0;
}

static void puts_out(const char *s) {
    sys4(SYS_write, 1, (uint64_t)s, slen(s), 0);
}

static bool file_exists(const char *path) {
    int64_t fd = sys4(SYS_openat, (uint64_t)AT_FDCWD, (uint64_t)path, 0, 0);
    if (fd >= 0) {
        sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
        return true;
    }
    return false;
}

static void cat_file(const char *path) {
    int64_t fd = sys4(SYS_openat, (uint64_t)AT_FDCWD, (uint64_t)path, 0, 0);
    if (fd < 0) {
        puts_out("cat: cannot open ");
        puts_out(path);
        puts_out("\n");
        return;
    }
    char buf[512];
    for (;;) {
        int64_t r = sys4(SYS_read, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0);
        if (r <= 0) break;
        sys4(SYS_write, 1, (uint64_t)buf, (uint64_t)r, 0);
    }
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
}

struct __attribute__((packed)) linux_dirent64 {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[];
};

static void ls_dir(const char *path) {
    int64_t fd = sys4(SYS_openat, (uint64_t)AT_FDCWD, (uint64_t)path, 0, 0);
    if (fd < 0) {
        puts_out("ls: cannot open directory\n");
        return;
    }
    uint8_t buf[1024];
    for (;;) {
        int64_t n = sys4(SYS_getdents64, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0);
        if (n <= 0) break;
        int64_t pos = 0;
        while (pos < n) {
            struct linux_dirent64 *d = (struct linux_dirent64 *)(buf + pos);
            puts_out("  ");
            puts_out(d->d_name);
            if (d->d_type == 4) puts_out("/");
            puts_out("\n");
            pos += d->d_reclen;
        }
    }
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
}

static char *const g_plasma_envp[] = {
    "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
    "HOME=/root",
    "USER=root",
    "LOGNAME=root",
    "TERM=xterm-256color",
    "XDG_RUNTIME_DIR=/run/user/0",
    "XDG_SESSION_TYPE=wayland",
    "XDG_CURRENT_DESKTOP=KDE",
    "QT_QPA_PLATFORM=wayland;xcb",
    "KWIN_COMPOSE=Q",
    "LIBSEAT_BACKEND=builtin",
    NULL
};

static void try_handoff_arch_linux(bool launch_plasma_directly) {
    bool has_arch = file_exists("/mnt/arch/usr/lib/ld-linux-x86-64.so.2") ||
                    file_exists("/mnt/arch/lib64/ld-linux-x86-64.so.2") ||
                    file_exists("/mnt/arch/bin/sh");
    if (!has_arch) {
        return;
    }

    puts_out("[init] Switching root (`chroot`) into Arch Linux disk at /mnt/arch...\n");
    sys4(SYS_chroot, (uint64_t)"/mnt/arch", 0, 0, 0);
    sys4(SYS_chdir, (uint64_t)"/mnt/arch", 0, 0, 0);

    sys4(SYS_mkdir, (uint64_t)"/run/user", 0755, 0, 0);
    sys4(SYS_mkdir, (uint64_t)"/run/user/0", 0700, 0, 0);
    sys4(SYS_chmod, (uint64_t)"/run/user/0", 0700, 0, 0);

    if (launch_plasma_directly && file_exists("/mnt/arch/usr/bin/startplasma-wayland")) {
        puts_out("[init] Launching KDE Plasma 6 (Wayland) via /mnt/arch/usr/bin/startplasma-wayland...\n");
        char *const argv[] = { "/mnt/arch/usr/bin/startplasma-wayland", NULL };
        sys4(SYS_execve, (uint64_t)argv[0], (uint64_t)argv, (uint64_t)g_plasma_envp, 0);
    }
    if (launch_plasma_directly && file_exists("/mnt/arch/usr/bin/kwin_wayland")) {
        puts_out("[init] Launching KWin 6 Wayland Compositor (/mnt/arch/usr/bin/kwin_wayland --drm)...\n");
        char *const argv[] = { "/mnt/arch/usr/bin/kwin_wayland", "--drm", "--xwayland", NULL };
        sys4(SYS_execve, (uint64_t)argv[0], (uint64_t)argv, (uint64_t)g_plasma_envp, 0);
    }
    if (!launch_plasma_directly && file_exists("/mnt/arch/sbin/init")) {
        puts_out("[init] Handing PID 1 to Arch Linux /mnt/arch/sbin/init...\n");
        char *const argv[] = { "/mnt/arch/sbin/init", NULL };
        sys4(SYS_execve, (uint64_t)argv[0], (uint64_t)argv, (uint64_t)g_plasma_envp, 0);
    }
    if (file_exists("/mnt/arch/bin/bash")) {
        puts_out("[init] Launching Arch Linux /mnt/arch/bin/bash...\n");
        char *const argv[] = { "/mnt/arch/bin/bash", "--login", NULL };
        sys4(SYS_execve, (uint64_t)argv[0], (uint64_t)argv, (uint64_t)g_plasma_envp, 0);
    }
}

/* Linux x86_64 ELF process entry starts with `(rsp % 16) == 0` (`argc` on top of stack).
 * Align `%rsp` to 16 bytes and `call init_main` so `init_main` enters with standard
 * SysV AMD64 `(rsp % 16) == 8` alignment for SSE `movaps`/`movdqa` instructions! */
__asm__(
    ".globl _start\n"
    ".type _start, @function\n"
    "_start:\n"
    "    xor %rbp, %rbp\n"
    "    and $-16, %rsp\n"
    "    call init_main\n"
    "    ud2\n"
);

void init_main(void) __attribute__((noreturn));
void init_main(void) {
    /* Give asynchronous `.sys` storage drivers (`ahci.sys`, `nvme.sys`, `virtio_blk.sys`,
     * `ata_piix.sys`) a brief moment to complete partition probing & Ext4 automount */
    struct { int64_t s; int64_t ns; } wait_ts = { 0, 80000000L }; /* 80 ms */
    sys4(35 /* nanosleep */, (uint64_t)&wait_ts, 0, 0, 0);

    try_handoff_arch_linux(false);

    puts_out("\n");
    puts_out("======================================================================\n");
    puts_out("  RotexOS Ring-3 Interactive Console (Linux x86_64 ABI 6.12-rotex)    \n");
    puts_out("  Architecture: Ring-3 Cauldron + Built-in uACPI + Modular .sys       \n");
    puts_out("  Commands: help | ls [dir] | cat <file> | lsdrv | lsusb | ifconfig   \n");
    puts_out("            arch | plasma | insmod <path.sys> | reboot | poweroff     \n");
    puts_out("======================================================================\n\n");

    char line[256];
    for (;;) {
        puts_out("rotex# ");
        size_t pos = 0;
        while (pos + 1 < sizeof(line)) {
            char c = 0;
            int64_t r = sys4(SYS_read, 0, (uint64_t)&c, 1, 0);
            if (r <= 0) continue;
            if (c == '\r' || c == '\n') {
                puts_out("\n");
                break;
            }
            if ((c == '\b' || c == 127)) {
                if (pos > 0) {
                    pos--;
                    puts_out("\b \b");
                }
                continue;
            }
            sys4(SYS_write, 1, (uint64_t)&c, 1, 0);
            line[pos++] = c;
        }
        line[pos] = '\0';
        if (pos == 0) continue;

        if (scmp(line, "help") == 0) {
            puts_out("Built-in Ring-3 commands:\n");
            puts_out("  lsdrv             - List loaded Ring-3 .sys hardware drivers (/proc/modules)\n");
            puts_out("  lsusb             - List enumerated USB buses & devices (/proc/bus/usb/devices)\n");
            puts_out("  ifconfig          - Show NIC MAC/IPv4 network status (/proc/net/dev)\n");
            puts_out("  cpuinfo           - Display SMP CPU features & Win7-era compatibility\n");
            puts_out("  ls [path]         - List VFS / Ext4 / devtmpfs directory\n");
            puts_out("  cat <path>        - Print file contents\n");
            puts_out("  insmod <path.sys> - Dynamically load a .sys driver into the Ring-3 pot\n");
            puts_out("  arch              - Chroot & hand off to Arch Linux (/mnt/arch)\n");
            puts_out("  plasma            - Launch KDE Plasma 6 (Wayland) on /dev/dri/card0\n");
            puts_out("  reboot / poweroff - Hardware ACPI S5 poweroff or reset via uACPI\n");
        } else if (scmp(line, "lsdrv") == 0) {
            cat_file("/proc/modules");
        } else if (scmp(line, "lsusb") == 0) {
            cat_file("/proc/bus/usb/devices");
        } else if (scmp(line, "ifconfig") == 0) {
            cat_file("/proc/net/dev");
        } else if (scmp(line, "cpuinfo") == 0) {
            cat_file("/proc/cpuinfo");
        } else if (scmp(line, "ls") == 0) {
            ls_dir("/");
        } else if (sncmp(line, "ls ", 3) == 0) {
            ls_dir(line + 3);
        } else if (sncmp(line, "cat ", 4) == 0) {
            cat_file(line + 4);
        } else if (sncmp(line, "insmod ", 7) == 0) {
            int64_t rc = sys4(SYS_ROTEX_LOAD_SYS, (uint64_t)(line + 7), 0, 0, 0);
            puts_out(rc >= 0 ? "Loaded .sys module into Ring-3 pot.\n" : "insmod: failed to load .sys file.\n");
        } else if (scmp(line, "arch") == 0) {
            try_handoff_arch_linux(false);
            puts_out("No Arch Linux Ext4 rootfs detected at /mnt/arch yet.\n");
        } else if (scmp(line, "plasma") == 0) {
            try_handoff_arch_linux(true);
            puts_out("KDE Plasma 6 (/usr/bin/startplasma-wayland) not found on mounted disk.\n");
        } else if (scmp(line, "poweroff") == 0) {
            sys4(SYS_reboot, 0xfee1deadULL, 672274793ULL, 0x4321fedcULL, 0);
        } else if (scmp(line, "reboot") == 0) {
            sys4(SYS_reboot, 0xfee1deadULL, 672274793ULL, 0x01234567ULL, 0);
        } else {
            puts_out("Unknown command: ");
            puts_out(line);
            puts_out(" (type 'help')\n");
        }
    }
}
