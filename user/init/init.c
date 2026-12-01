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
#define SYS_nanosleep   35
#define SYS_socket      41
#define SYS_connect     42
#define SYS_fork        57
#define SYS_execve      59
#define SYS_exit        60
#define SYS_wait4       61
#define SYS_kill        62
#define SYS_uname       63
#define SYS_getcwd      79
#define SYS_chdir       80
#define SYS_rename      82
#define SYS_mkdir       83
#define SYS_rmdir       84
#define SYS_unlink      87
#define SYS_chmod       90
#define SYS_sysinfo     99
#define SYS_getuid      102
#define SYS_getgid      104
#define SYS_geteuid     107
#define SYS_getegid     108
#define SYS_getpid      39
#define SYS_getppid     110
#define SYS_statfs      137
#define SYS_chroot      161
#define SYS_reboot      169
#define SYS_sethostname 170
#define SYS_getdents64  217
#define SYS_clock_gettime 228
#define SYS_openat      257
#define SYS_ROTEX_LOAD_SYS 0x100A

#define AT_FDCWD        (-100)
#define AF_INET         2
#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define CLOCK_REALTIME  0
#define CLOCK_MONOTONIC 1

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

static void put_uint(uint64_t v) {
    char buf[24];
    int i = 0;
    if (v == 0) { puts_out("0"); return; }
    while (v > 0) { buf[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) sys4(SYS_write, 1, (uint64_t)&buf[--i], 1, 0);
}

static void put_2d(uint64_t v) {
    char b[2] = { (char)('0' + (v / 10) % 10), (char)('0' + (v % 10)) };
    sys4(SYS_write, 1, (uint64_t)b, 2, 0);
}

static bool parse_ipv4(const char *s, uint8_t out[4]) {
    for (int i = 0; i < 4; i++) {
        uint32_t val = 0;
        if (*s < '0' || *s > '9') return false;
        while (*s >= '0' && *s <= '9') { val = val * 10 + (uint32_t)(*s - '0'); s++; }
        if (val > 255) return false;
        out[i] = (uint8_t)val;
        if (i < 3) {
            if (*s != '.') return false;
            s++;
        }
    }
    return (*s == '\0' || *s == ' ' || *s == ':');
}

static void cmd_date(void) {
    struct { int64_t sec; int64_t nsec; } ts = {0, 0};
    if (sys4(SYS_clock_gettime, CLOCK_REALTIME, (uint64_t)&ts, 0, 0) < 0) {
        puts_out("date: clock_gettime failed\n");
        return;
    }
    int64_t days = ts.sec / 86400;
    int64_t rem  = ts.sec % 86400;
    if (rem < 0) { rem += 86400; days--; }
    uint64_t hh = (uint64_t)(rem / 3600);
    uint64_t mm = (uint64_t)((rem % 3600) / 60);
    uint64_t ss = (uint64_t)(rem % 60);

    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365*yoe + yoe/4 - yoe/100);
    uint64_t mp = (5*doy + 2) / 153;
    uint64_t d = doy - (153*mp + 2)/5 + 1;
    uint64_t m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);

    put_uint((uint64_t)y); puts_out("-"); put_2d(m); puts_out("-"); put_2d(d);
    puts_out(" "); put_2d(hh); puts_out(":"); put_2d(mm); puts_out(":"); put_2d(ss);
    puts_out(" UTC\n");
}

static void cmd_uptime(void) {
    struct {
        int64_t uptime;
        uint64_t loads[3];
        uint64_t totalram, freeram, sharedram, bufferram;
        uint64_t totalswap, freeswap;
        uint16_t procs, pad;
        uint64_t totalhigh, freehigh;
        uint32_t mem_unit;
        char _f[8];
    } si;
    if (sys4(SYS_sysinfo, (uint64_t)&si, 0, 0, 0) < 0) {
        puts_out("uptime: sysinfo failed\n");
        return;
    }
    uint64_t up = (uint64_t)si.uptime;
    puts_out("up ");
    put_uint(up / 3600); puts_out("h ");
    put_uint((up % 3600) / 60); puts_out("m ");
    put_uint(up % 60); puts_out("s, procs=");
    put_uint(si.procs);
    puts_out(", free=");
    put_uint((si.freeram * si.mem_unit) / (1024 * 1024));
    puts_out("/");
    put_uint((si.totalram * si.mem_unit) / (1024 * 1024));
    puts_out(" MB\n");
}

static void cmd_uname(bool all) {
    struct {
        char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65];
    } uts;
    if (sys4(SYS_uname, (uint64_t)&uts, 0, 0, 0) < 0) return;
    puts_out(uts.sysname);
    if (all) {
        puts_out(" "); puts_out(uts.nodename);
        puts_out(" "); puts_out(uts.release);
        puts_out(" "); puts_out(uts.version);
        puts_out(" "); puts_out(uts.machine);
    }
    puts_out("\n");
}

static void cmd_id(void) {
    puts_out("uid="); put_uint((uint64_t)sys4(SYS_getuid, 0, 0, 0, 0));
    puts_out(" euid="); put_uint((uint64_t)sys4(SYS_geteuid, 0, 0, 0, 0));
    puts_out(" gid="); put_uint((uint64_t)sys4(SYS_getgid, 0, 0, 0, 0));
    puts_out(" egid="); put_uint((uint64_t)sys4(SYS_getegid, 0, 0, 0, 0));
    puts_out(" pid="); put_uint((uint64_t)sys4(SYS_getpid, 0, 0, 0, 0));
    puts_out(" ppid="); put_uint((uint64_t)sys4(SYS_getppid, 0, 0, 0, 0));
    puts_out("\n");
}

static void cmd_df(void) {
    struct {
        int64_t f_type, f_bsize;
        uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
        int32_t f_fsid[2];
        int64_t f_namelen, f_frsize, f_flags, f_spare[4];
    } sfs;
    if (sys4(SYS_statfs, (uint64_t)"/", (uint64_t)&sfs, 0, 0) < 0) {
        puts_out("df: statfs failed\n");
        return;
    }
    uint64_t total_kb = (sfs.f_blocks * (uint64_t)sfs.f_bsize) / 1024;
    uint64_t free_kb  = (sfs.f_bfree * (uint64_t)sfs.f_bsize) / 1024;
    puts_out("Filesystem   Total(KB)   Used(KB)   Avail(KB)   Mounted on\n");
    puts_out("rotex-vfs    "); put_uint(total_kb);
    puts_out("      "); put_uint(total_kb - free_kb);
    puts_out("      "); put_uint(free_kb);
    puts_out("       /\n");
}

static bool resolve_host(const char *host, uint8_t out_ip[4]) {
    if (parse_ipv4(host, out_ip)) return true;

    /* Build minimal DNS A-record query to 8.8.8.8:53 */
    uint8_t pkt[128];
    for (int i = 0; i < 128; i++) pkt[i] = 0;
    pkt[0] = 0x12; pkt[1] = 0x34; /* Transaction ID */
    pkt[2] = 0x01; pkt[3] = 0x00; /* Standard query, recursion desired */
    pkt[5] = 0x01;                /* QDCOUNT = 1 */

    int pos = 12;
    const char *p = host;
    while (*p && *p != ' ' && *p != '/' && pos < 100) {
        int lpos = pos++;
        int cnt = 0;
        while (*p && *p != '.' && *p != ' ' && *p != '/' && pos < 110) {
            pkt[pos++] = (uint8_t)*p++;
            cnt++;
        }
        pkt[lpos] = (uint8_t)cnt;
        if (*p == '.') p++;
    }
    pkt[pos++] = 0;          /* Root label */
    pkt[pos++] = 0; pkt[pos++] = 1; /* QTYPE = A */
    pkt[pos++] = 0; pkt[pos++] = 1; /* QCLASS = IN */

    struct { uint16_t family; uint16_t port; uint8_t addr[4]; uint8_t zero[8]; } sa = {
        AF_INET, 0x3500 /* port 53 big-endian */, {8, 8, 8, 8}, {0}
    };
    int64_t fd = sys4(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0);
    if (fd < 0) return false;
    if (sys4(SYS_connect, (uint64_t)fd, (uint64_t)&sa, sizeof(sa), 0) < 0) {
        sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
        return false;
    }
    sys4(SYS_write, (uint64_t)fd, (uint64_t)pkt, (uint64_t)pos, 0);
    uint8_t resp[256];
    int64_t n = sys4(SYS_read, (uint64_t)fd, (uint64_t)resp, sizeof(resp), 0);
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
    if (n >= 16 && (resp[7] > 0 || resp[6] > 0)) {
        /* Last 4 bytes of a simple A-record response hold the IPv4 address */
        out_ip[0] = resp[n - 4];
        out_ip[1] = resp[n - 3];
        out_ip[2] = resp[n - 2];
        out_ip[3] = resp[n - 1];
        return true;
    }
    return false;
}

static void cmd_ping(const char *ip_str) {
    uint8_t ip[4];
    if (!resolve_host(ip_str, ip)) {
        puts_out("ping: cannot resolve "); puts_out(ip_str); puts_out("\n");
        return;
    }
    struct { uint16_t family; uint16_t port; uint8_t addr[4]; uint8_t zero[8]; } sa = {
        AF_INET, 0x5000 /* port 80 big-endian */, {ip[0], ip[1], ip[2], ip[3]}, {0}
    };
    struct { int64_t s, ns; } t0 = {0,0}, t1 = {0,0};
    sys4(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)&t0, 0, 0);
    int64_t fd = sys4(SYS_socket, AF_INET, SOCK_STREAM, 0, 0);
    if (fd < 0) { puts_out("ping: socket() failed\n"); return; }
    int64_t rc = sys4(SYS_connect, (uint64_t)fd, (uint64_t)&sa, sizeof(sa), 0);
    sys4(SYS_clock_gettime, CLOCK_MONOTONIC, (uint64_t)&t1, 0, 0);
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
    uint64_t ms = (uint64_t)((t1.s - t0.s) * 1000 + (t1.ns - t0.ns) / 1000000);
    if (rc == 0) {
        puts_out("64 bytes from "); puts_out(ip_str);
        puts_out(": tcp_port=80 time="); put_uint(ms); puts_out(" ms\n");
    } else {
        puts_out("ping: connect to "); puts_out(ip_str); puts_out(":80 failed\n");
    }
}

static void cmd_curl(const char *arg) {
    uint8_t ip[4];
    char host[128];
    int hi = 0;
    while (arg[hi] && arg[hi] != ' ' && arg[hi] != '/' && hi < 127) {
        host[hi] = arg[hi];
        hi++;
    }
    host[hi] = '\0';
    if (!resolve_host(host, ip)) {
        puts_out("curl: cannot resolve "); puts_out(host); puts_out("\n");
        return;
    }
    const char *path = "/";
    const char *p = arg;
    while (*p && *p != ' ') p++;
    if (*p == ' ') { while (*p == ' ') p++; if (*p) path = p; }

    struct { uint16_t family; uint16_t port; uint8_t addr[4]; uint8_t zero[8]; } sa = {
        AF_INET, 0x5000, {ip[0], ip[1], ip[2], ip[3]}, {0}
    };
    int64_t fd = sys4(SYS_socket, AF_INET, SOCK_STREAM, 0, 0);
    if (fd < 0) { puts_out("curl: socket() failed\n"); return; }
    if (sys4(SYS_connect, (uint64_t)fd, (uint64_t)&sa, sizeof(sa), 0) < 0) {
        puts_out("curl: connect failed\n");
        sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
        return;
    }
    char req[256];
    size_t pos = 0;
    const char *h1 = "GET ";
    for (int i = 0; h1[i]; i++) req[pos++] = h1[i];
    for (int i = 0; path[i] && pos < 200; i++) req[pos++] = path[i];
    const char *h2 = " HTTP/1.0\r\nHost: rotexos\r\n\r\n";
    for (int i = 0; h2[i]; i++) req[pos++] = h2[i];
    sys4(SYS_write, (uint64_t)fd, (uint64_t)req, pos, 0);

    char buf[512];
    int64_t n;
    while ((n = sys4(SYS_read, (uint64_t)fd, (uint64_t)buf, sizeof(buf), 0)) > 0) {
        sys4(SYS_write, 1, (uint64_t)buf, (uint64_t)n, 0);
    }
    puts_out("\n");
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
}

static void cmd_battery(void) {
    int64_t fd = sys4(SYS_openat, AT_FDCWD, (uint64_t)"/proc/acpi/info", 0, 0);
    if (fd < 0) {
        puts_out("battery: /proc/acpi/info not available\n");
        return;
    }
    char buf[512];
    int64_t n = sys4(SYS_read, (uint64_t)fd, (uint64_t)buf, sizeof(buf) - 1, 0);
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
    if (n > 0) {
        buf[n] = '\0';
        puts_out(buf);
        if (buf[n - 1] != '\n') puts_out("\n");
    } else {
        puts_out("battery: no ACPI power data\n");
    }
}

static void cmd_beep(void) {
    int64_t fd = sys4(SYS_openat, AT_FDCWD, (uint64_t)"/dev/dsp", 1 /* O_WRONLY */, 0);
    if (fd < 0) {
        puts_out("beep: /dev/dsp not available\n");
        return;
    }
    /* 440 Hz square wave at 48000 Hz stereo 16-bit PCM (~100 ms) */
    int16_t pcm[1024];
    for (int i = 0; i < 512; i++) {
        int16_t val = ((i / 54) & 1) ? 8000 : -8000;
        pcm[i * 2]     = val;
        pcm[i * 2 + 1] = val;
    }
    for (int c = 0; c < 8; c++) {
        sys4(SYS_write, (uint64_t)fd, (uint64_t)pcm, sizeof(pcm), 0);
    }
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
    puts_out("Played 440 Hz test tone on /dev/dsp\n");
}

static void cmd_fbinfo(void) {
    int64_t fd = sys4(SYS_openat, AT_FDCWD, (uint64_t)"/dev/fb0", 0, 0);
    if (fd < 0) {
        puts_out("fbinfo: /dev/fb0 not available\n");
        return;
    }
    uint32_t vinfo[40];
    for (int i = 0; i < 40; i++) vinfo[i] = 0;
    if (sys4(16 /* SYS_ioctl */, (uint64_t)fd, 0x4600 /* FBIOGET_VSCREENINFO */, (uint64_t)vinfo, 0) == 0) {
        puts_out("Framebuffer /dev/fb0: ");
        put_uint(vinfo[0]); puts_out("x"); put_uint(vinfo[1]);
        puts_out(" @ "); put_uint(vinfo[6]); puts_out(" bpp\n");
    } else {
        puts_out("fbinfo: FBIOGET_VSCREENINFO failed\n");
    }
    sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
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
            puts_out("  date              - Show current UTC date & time (clock_gettime)\n");
            puts_out("  uptime / free     - Show system uptime, processes & memory (sysinfo)\n");
            puts_out("  uname [-a]        - Print kernel & machine information\n");
            puts_out("  hostname [name]   - Get or set system hostname\n");
            puts_out("  id                - Show uid/gid/pid/ppid\n");
            puts_out("  pwd / cd <dir>    - Print or change working directory\n");
            puts_out("  ls [dir] / df     - List directory or show filesystem usage\n");
            puts_out("  cat <file>        - Print file contents\n");
            puts_out("  touch <f> / rm <f>- Create or remove a file\n");
            puts_out("  mkdir <d>/rmdir<d>- Create or remove a directory\n");
            puts_out("  mv <old> <new>    - Rename/move a file\n");
            puts_out("  echo <text>       - Print text to console\n");
            puts_out("  clear             - Clear screen\n");
            puts_out("  ping <ip>         - TCP/IPv4 latency probe (port 80)\n");
            puts_out("  curl <ip> [path]  - Fetch HTTP/1.0 page over AF_INET\n");
            puts_out("  ifconfig / wifi   - Show NIC & Wi-Fi status (/proc/net/dev)\n");
            puts_out("  wifi-connect <s> [p] - Connect Wi-Fi to SSID with optional password\n");
            puts_out("  battery / power   - Show ACPI battery %, AC & thermal info\n");
            puts_out("  beep / audio      - Play 440 Hz PCM test tone via /dev/dsp\n");
            puts_out("  fbinfo            - Show /dev/fb0 display resolution & bpp\n");
            puts_out("  ps / sleep <sec>  - Show process info or sleep N seconds\n");
            puts_out("  kill <pid>        - Send SIGTERM to a process\n");
            puts_out("  lsdrv / lsusb     - List loaded .sys drivers & USB devices\n");
            puts_out("  cpuinfo           - Display SMP CPU features\n");
            puts_out("  insmod <path.sys> - Dynamically load a .sys driver into the Ring-3 pot\n");
            puts_out("  arch / plasma     - Hand off to Arch Linux or KDE Plasma 6\n");
            puts_out("  reboot / poweroff - Hardware ACPI S5 poweroff or reset via uACPI\n");
        } else if (scmp(line, "date") == 0) {
            cmd_date();
        } else if (scmp(line, "uptime") == 0 || scmp(line, "free") == 0) {
            cmd_uptime();
        } else if (scmp(line, "uname") == 0) {
            cmd_uname(false);
        } else if (scmp(line, "uname -a") == 0) {
            cmd_uname(true);
        } else if (scmp(line, "hostname") == 0) {
            struct { char s[65], n[65], r[65], v[65], m[65], d[65]; } u;
            if (sys4(SYS_uname, (uint64_t)&u, 0, 0, 0) == 0) { puts_out(u.n); puts_out("\n"); }
        } else if (sncmp(line, "hostname ", 9) == 0) {
            sys4(SYS_sethostname, (uint64_t)(line + 9), slen(line + 9), 0, 0);
        } else if (scmp(line, "id") == 0) {
            cmd_id();
        } else if (scmp(line, "pwd") == 0) {
            char cwd[256];
            if (sys4(SYS_getcwd, (uint64_t)cwd, sizeof(cwd), 0, 0) >= 0) {
                puts_out(cwd); puts_out("\n");
            }
        } else if (sncmp(line, "cd ", 3) == 0) {
            if (sys4(SYS_chdir, (uint64_t)(line + 3), 0, 0, 0) < 0) puts_out("cd: failed\n");
        } else if (scmp(line, "df") == 0) {
            cmd_df();
        } else if (sncmp(line, "touch ", 6) == 0) {
            int64_t fd = sys4(SYS_openat, AT_FDCWD, (uint64_t)(line + 6), 0101 /* O_CREAT|O_WRONLY */, 0644);
            if (fd >= 0) sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
            else puts_out("touch: failed\n");
        } else if (sncmp(line, "rm ", 3) == 0) {
            if (sys4(SYS_unlink, (uint64_t)(line + 3), 0, 0, 0) < 0) puts_out("rm: failed\n");
        } else if (sncmp(line, "mkdir ", 6) == 0) {
            if (sys4(SYS_mkdir, (uint64_t)(line + 6), 0755, 0, 0) < 0) puts_out("mkdir: failed\n");
        } else if (sncmp(line, "rmdir ", 6) == 0) {
            if (sys4(SYS_rmdir, (uint64_t)(line + 6), 0, 0, 0) < 0) puts_out("rmdir: failed\n");
        } else if (sncmp(line, "mv ", 3) == 0) {
            char *sp = line + 3;
            while (*sp && *sp != ' ') sp++;
            if (*sp == ' ') {
                *sp = '\0';
                if (sys4(SYS_rename, (uint64_t)(line + 3), (uint64_t)(sp + 1), 0, 0) < 0)
                    puts_out("mv: failed\n");
            } else {
                puts_out("mv: usage: mv <old> <new>\n");
            }
        } else if (sncmp(line, "echo ", 5) == 0) {
            puts_out(line + 5); puts_out("\n");
        } else if (scmp(line, "clear") == 0) {
            puts_out("\033[2J\033[H");
        } else if (sncmp(line, "ping ", 5) == 0) {
            cmd_ping(line + 5);
        } else if (sncmp(line, "curl ", 5) == 0) {
            cmd_curl(line + 5);
        } else if (sncmp(line, "wget ", 5) == 0) {
            cmd_curl(line + 5);
        } else if (scmp(line, "battery") == 0 || scmp(line, "power") == 0) {
            cmd_battery();
        } else if (scmp(line, "beep") == 0 || scmp(line, "audio") == 0) {
            cmd_beep();
        } else if (scmp(line, "fbinfo") == 0) {
            cmd_fbinfo();
        } else if (sncmp(line, "wifi-connect ", 13) == 0) {
            const char *args = line + 13;
            int64_t fd = sys4(SYS_openat, AT_FDCWD, (uint64_t)"/etc/wifi.conf", 01101 /* O_CREAT|O_WRONLY|O_TRUNC */, 0644);
            if (fd >= 0) {
                sys4(SYS_write, (uint64_t)fd, (uint64_t)args, slen(args), 0);
                sys4(SYS_write, (uint64_t)fd, (uint64_t)"\n", 1, 0);
                sys4(SYS_close, (uint64_t)fd, 0, 0, 0);
                sys4(SYS_ROTEX_LOAD_SYS, (uint64_t)"/drivers/wn821n_wifi.sys", 0, 0, 0);
                puts_out("Wi-Fi credentials saved to /etc/wifi.conf and wn821n_wifi.sys notified.\n");
            } else {
                puts_out("wifi-connect: failed to write /etc/wifi.conf\n");
            }
        } else if (scmp(line, "wifi") == 0) {
            cat_file("/proc/net/dev");
            cat_file("/proc/bus/usb/devices");
        } else if (scmp(line, "ps") == 0) {
            cmd_uptime();
            cmd_id();
        } else if (sncmp(line, "sleep ", 6) == 0) {
            int64_t sec = 0;
            const char *s = line + 6;
            while (*s >= '0' && *s <= '9') { sec = sec * 10 + (*s - '0'); s++; }
            struct { int64_t s, ns; } ts = { sec, 0 };
            sys4(SYS_nanosleep, (uint64_t)&ts, 0, 0, 0);
        } else if (sncmp(line, "kill ", 5) == 0) {
            int64_t pid = 0;
            const char *s = line + 5;
            while (*s >= '0' && *s <= '9') { pid = pid * 10 + (*s - '0'); s++; }
            if (sys4(SYS_kill, (uint64_t)pid, 15 /* SIGTERM */, 0, 0) < 0)
                puts_out("kill: failed\n");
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
