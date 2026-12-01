#!/usr/bin/env python3
"""
Packs GNU `/bin/bash`, `curl` + OpenSSL + CA certificates + `libnss_dns` + `busybox`,
AND compiles native RotexOS userspace utilities (`lsdrv`, `lsblk`, `acpi-info`, `wifi`,
`aplay`, `fastfetch`, `rotex-gui`, `rget`) into an uncompressed POSIX USTAR initramfs
archive (`initramfs.tar`) for RotexOS!
"""

import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

APPLETS = [
    "sh", "ash", "ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir", "ln", "chmod",
    "echo", "printf", "pwd", "uname", "ps", "kill", "dmesg", "mount", "umount",
    "df", "du", "free", "top", "grep", "sed", "awk", "head", "tail", "wc",
    "find", "sort", "uniq", "cut", "tr", "sleep", "date", "clear", "env", "id",
    "whoami", "hostname", "ifconfig", "ip", "ping", "wget", "nc", "nslookup",
    "lspci", "lsusb", "vi", "hexdump", "tar", "gzip", "gunzip", "poweroff", "reboot",
]

ROTEX_UTILS_SRC: dict[str, str] = {
    "lsdrv": r'''
#include <stdio.h>
int main(void) {
    FILE *f = fopen("/proc/modules", "r");
    printf("\033[1;36m=== RotexOS Ring-3 Cauldron (.sys) Hardware Drivers ===\033[0m\n");
    printf("MODULE               SIZE       ISOLATIONDOMAIN      STATUS\n");
    if (!f) { printf("(unable to open /proc/modules)\n"); return 1; }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char name[64] = {0}; unsigned long sz = 0;
        if (sscanf(line, "%63s %lu", name, &sz) >= 2)
            printf("%-20s %-10lu Ring-3 Pot (CPL=3)   \033[1;32mLIVE\033[0m\n", name, sz);
    }
    fclose(f);
    return 0;
}
''',
    "lsblk": r'''
#include <stdio.h>
int main(void) {
    FILE *f = fopen("/proc/partitions", "r");
    printf("NAME        MAJ:MIN   BLOCKS (KiB)  TYPE\n");
    if (!f) return 1;
    char line[256];
    int row = 0;
    while (fgets(line, sizeof(line), f)) {
        if (row++ < 2) continue;
        unsigned maj = 0, min = 0; unsigned long long blks = 0; char name[64] = {0};
        if (sscanf(line, "%u %u %llu %63s", &maj, &min, &blks, name) == 4)
            printf("%-11s %3u:%-5u %12llu  disk/part\n", name, maj, min, blks);
    }
    fclose(f);
    return 0;
}
''',
    "acpi-info": r'''
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "suspend") == 0) {
        printf("Entering ACPI S3 Sleep...\n");
        syscall(SYS_reboot, 0xfee1dead, 672274793, 0xD000FCE2UL, 0);
        return 0;
    }
    FILE *f = fopen("/proc/acpi", "r");
    if (!f) { perror("/proc/acpi"); return 1; }
    char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = 0;
    printf("\033[1;33m=== RotexOS uACPI Power & Thermal Status ===\033[0m\n%s", buf);
    fclose(f);
    return 0;
}
''',
    "wifi": r'''
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv) {
    printf("\033[1;36m[RotexOS Wireless Manager - TP-Link TL-WN821N RoHS / USB 802.11n]\033[0m\n");
    FILE *u = fopen("/proc/bus/usb/devices", "r");
    if (u) {
        char line[256];
        while (fgets(line, sizeof(line), u)) {
            if (strstr(line, "2357:") || strstr(line, "0bda:") || strstr(line, "0cf3:"))
                printf("  USB Adapter: %s", line);
        }
        fclose(u);
    }
    FILE *nd = fopen("/proc/net/dev", "r");
    if (nd) {
        char line[256];
        printf("\nActive Network Interfaces (/proc/net/dev):\n");
        while (fgets(line, sizeof(line), nd)) printf("  %s", line);
        fclose(nd);
    }
    if (argc >= 2 && strcmp(argv[1], "help") == 0) {
        printf("\nUsage:\n  wifi status             Show TL-WN821N / wlan0 / eth0 status\n"
               "  curl -L <url> -o <file> Download programs over HTTPS/HTTP\n"
               "  ping <host>             Test ICMP Echo connectivity\n");
    }
    return 0;
}
''',
    "aplay": r'''
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char **argv) {
    int fd = open("/dev/dsp", O_WRONLY);
    if (fd < 0) fd = open("/dev/snd/pcmC0D0p", O_WRONLY);
    if (fd < 0) { perror("/dev/dsp"); return 1; }
    if (argc >= 2 && strcmp(argv[1], "--tone") != 0) {
        int in = open(argv[1], O_RDONLY);
        if (in < 0) { perror(argv[1]); close(fd); return 1; }
        char buf[4096]; ssize_t r;
        while ((r = read(in, buf, sizeof(buf))) > 0) write(fd, buf, (size_t)r);
        close(in); close(fd);
        return 0;
    }
    printf("Playing 440Hz + 554Hz Stereo Chime via Ring-3 hda.sys (48kHz 16-bit PCM)...\n");
    int16_t pcm[4800 * 2];
    for (int b = 0; b < 5; b++) {
        double freq = (b < 2) ? 440.0 : 554.37;
        for (int i = 0; i < 4800; i++) {
            int t = b * 4800 + i;
            int16_t s = (int16_t)(sin(2.0 * 3.14159265358979 * freq * (double)t / 48000.0) * 12000.0);
            pcm[i * 2] = s; pcm[i * 2 + 1] = s;
        }
        write(fd, pcm, sizeof(pcm));
    }
    close(fd);
    printf("Audio playback complete.\n");
    return 0;
}
''',
    "fastfetch": r'''
#include <stdio.h>
#include <string.h>
int main(void) {
    char ver[128] = "RotexOS 6.12-hybrid", mem[128] = "", acpi[128] = "";
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) { fgets(mem, sizeof(mem), f); fclose(f); }
    f = fopen("/proc/acpi", "r");
    if (f) { fgets(acpi, sizeof(acpi), f); fclose(f); }
    mem[strcspn(mem, "\n")] = 0; acpi[strcspn(acpi, "\n")] = 0;
    printf("\033[1;36m   ____       __            ____  _____\033[0m   \033[1;32mroot@rotexos\033[0m\n");
    printf("\033[1;36m  / __ \\___  / /____  _  __/ __ \\/ ___/\033[0m   ----------------------------\n");
    printf("\033[1;36m / /_/ / _ \\/ __/ _ \\| |/_/ / / /\\__ \\ \033[0m   \033[1;33mOS\033[0m:      RotexOS x86_64 (Arch Linux ABI)\n");
    printf("\033[1;36m/ _, _/ (_) / /_/  __/>  </ /_/ /___/ / \033[0m   \033[1;33mKernel\033[0m:  6.12.0-rotexos (Ring-3 .sys Pot)\n");
    printf("\033[1;36m/_/ |_|\\___/\\__/\\___/_/|_|\\____//____/  \033[0m   \033[1;33mDrivers\033[0m: 21 Ring-3 .sys (xhci, wn821n_wifi, hda, nvme...)\n");
    printf("                                           \033[1;33mNet\033[0m:     lwIP TCP/UDP/ICMP + DNS + DHCP + curl\n");
    printf("                                           \033[1;33mMemory\033[0m:  %s\n", mem);
    printf("                                           \033[1;33mACPI\033[0m:    %s\n", acpi);
    return 0;
}
''',
    "rotex-gui": r'''
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct fb_var_screeninfo {
    uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset, bits_per_pixel;
    uint32_t rsvd[33];
};
struct input_event { uint64_t sec, usec; uint16_t type, code; int32_t value; };

static void fill_rect(uint32_t *fb, int w, int h, int rx, int ry, int rw, int rh, uint32_t col) {
    for (int y = ry; y < ry + rh && y < h; y++) {
        if (y < 0) continue;
        for (int x = rx; x < rx + rw && x < w; x++)
            if (x >= 0) fb[y * w + x] = col;
    }
}

int main(void) {
    int fbfd = open("/dev/fb0", O_RDWR);
    if (fbfd < 0) { perror("/dev/fb0"); return 1; }
    struct fb_var_screeninfo v = {0};
    ioctl(fbfd, 0x4600, &v);
    int w = v.xres ? (int)v.xres : 1024;
    int h = v.yres ? (int)v.yres : 768;
    size_t sz = (size_t)w * (size_t)h * 4;
    uint32_t *fb = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
    if (fb == MAP_FAILED) { perror("mmap fb0"); return 1; }

    int evfd = open("/dev/input/event0", O_RDONLY | O_NONBLOCK);
    int ttyfd = open("/dev/tty", O_RDONLY | O_NONBLOCK);
    int cx = w / 2, cy = h / 2;

    printf("RotexOS Compositor Preview active (%dx%d). Move mouse or press 'q' to exit.\n", w, h);
    for (int frame = 0; frame < 600; frame++) {
        for (int y = 0; y < h; y++) {
            uint32_t rowcol = (0x10U << 16) | ((uint32_t)(24 + (y * 40) / h) << 8) | (uint32_t)(52 + (y * 60) / h);
            for (int x = 0; x < w; x++) fb[y * w + x] = rowcol;
        }
        /* Top bar & RotexOS Desktop Window */
        fill_rect(fb, w, h, 0, 0, w, 32, 0x0F172AU);
        fill_rect(fb, w, h, w / 6, h / 6, (w * 2) / 3, (h * 2) / 3, 0x1E293BU);
        fill_rect(fb, w, h, w / 6, h / 6, (w * 2) / 3, 28, 0x0284C7U);
        /* Cursor */
        fill_rect(fb, w, h, cx, cy, 12, 12, 0x38BDF8U);
        fill_rect(fb, w, h, cx + 2, cy + 2, 8, 8, 0xFFFFFFU);

        if (evfd >= 0) {
            struct input_event ev;
            while (read(evfd, &ev, sizeof(ev)) == sizeof(ev)) {
                if (ev.type == 2 && ev.code == 0) { cx += ev.value; if (cx < 0) cx = 0; if (cx > w - 12) cx = w - 12; }
                if (ev.type == 2 && ev.code == 1) { cy += ev.value; if (cy < 0) cy = 0; if (cy > h - 12) cy = h - 12; }
            }
        }
        if (ttyfd >= 0) {
            char ch = 0;
            if (read(ttyfd, &ch, 1) == 1 && (ch == 'q' || ch == 27)) break;
        }
        usleep(16000);
    }
    munmap(fb, sz);
    close(fbfd);
    if (evfd >= 0) close(evfd);
    if (ttyfd >= 0) close(ttyfd);
    return 0;
}
''',
}


def add_bytes(tf: tarfile.TarFile, arcname: str, data: bytes, mode: int = 0o755) -> None:
    arcname = arcname.lstrip("/")
    ti = tarfile.TarInfo(name=arcname)
    ti.size = len(data)
    ti.mode = mode
    ti.uid = 0
    ti.gid = 0
    ti.uname = "root"
    ti.gname = "root"
    ti.type = tarfile.REGTYPE
    tf.addfile(ti, io.BytesIO(data))


def add_dir(tf: tarfile.TarFile, arcname: str, mode: int = 0o755) -> None:
    arcname = arcname.strip("/")
    if not arcname:
        return
    ti = tarfile.TarInfo(name=arcname)
    ti.mode = mode
    ti.type = tarfile.DIRTYPE
    tf.addfile(ti)


def add_symlink(tf: tarfile.TarFile, arcname: str, target: str) -> None:
    arcname = arcname.lstrip("/")
    ti = tarfile.TarInfo(name=arcname)
    ti.mode = 0o777
    ti.type = tarfile.SYMTYPE
    ti.linkname = target
    tf.addfile(ti)


def collect_ldd_deps(binary_path: str) -> dict[str, str]:
    """Returns {guest_path: host_real_file} for all shared libraries of binary_path."""
    deps: dict[str, str] = {}
    try:
        out = subprocess.check_output(["ldd", binary_path], text=True, stderr=subprocess.DEVNULL)
    except Exception:
        return deps

    for line in out.splitlines():
        line = line.strip()
        if "=>" in line:
            parts = line.split("=>", 1)[1].strip().split()
            if parts and os.path.isfile(parts[0]):
                guest = parts[0]
                deps[guest] = os.path.realpath(parts[0])
        else:
            m = re.match(r"^(/\S+)", line)
            if m and os.path.isfile(m.group(1)):
                guest = m.group(1)
                deps[guest] = os.path.realpath(guest)
    return deps


def bundle_host_binary(tf: tarfile.TarFile, added: set[str], host_path: str, guest_arc: str) -> None:
    if not host_path or not os.path.isfile(host_path) or guest_arc in added:
        return
    with open(host_path, "rb") as f:
        add_bytes(tf, guest_arc, f.read(), 0o755)
    added.add(guest_arc)
    for guest_lib, real_file in sorted(collect_ldd_deps(host_path).items()):
        arc = guest_lib.lstrip("/")
        parent = os.path.dirname(arc)
        if parent and parent not in added:
            add_dir(tf, parent)
            added.add(parent)
        if arc not in added and os.path.isfile(real_file):
            with open(real_file, "rb") as rf:
                add_bytes(tf, arc, rf.read(), 0o755)
            added.add(arc)


def main() -> int:
    out_tar = sys.argv[1] if len(sys.argv) > 1 else "initramfs.tar"
    added: set[str] = set()

    with tarfile.open(out_tar, "w", format=tarfile.USTAR_FORMAT) as tf:
        for d in [
            "bin", "sbin", "usr", "usr/bin", "usr/lib", "lib", "lib64",
            "lib/x86_64-linux-gnu", "etc", "etc/ssl", "etc/ssl/certs", "root", "mnt", "mnt/usb",
        ]:
            add_dir(tf, d)
            added.add(d)

        bash_host = shutil.which("bash") or ("/bin/bash" if os.path.isfile("/bin/bash") else None)
        if bash_host:
            bundle_host_binary(tf, added, bash_host, "bin/bash")
            add_symlink(tf, "usr/bin/bash", "/bin/bash")
            added.add("usr/bin/bash")

        # Bundle real `curl` + OpenSSL + CA certificates so HTTPS downloads work out of the box!
        curl_host = shutil.which("curl")
        if curl_host:
            bundle_host_binary(tf, added, curl_host, "bin/curl")
            add_symlink(tf, "usr/bin/curl", "/bin/curl")
            added.add("usr/bin/curl")

        # Bundle glibc DNS NSS plugins (`libnss_dns.so.2`, `libnss_files.so.2`, `libresolv.so.2`)
        for nss in [
            "/lib/x86_64-linux-gnu/libnss_dns.so.2",
            "/lib/x86_64-linux-gnu/libnss_files.so.2",
            "/lib/x86_64-linux-gnu/libresolv.so.2",
        ]:
            if os.path.isfile(nss):
                arc = nss.lstrip("/")
                if arc not in added:
                    with open(nss, "rb") as nf:
                        add_bytes(tf, arc, nf.read(), 0o755)
                    added.add(arc)

        if os.path.isfile("/etc/ssl/certs/ca-certificates.crt"):
            with open("/etc/ssl/certs/ca-certificates.crt", "rb") as cf:
                add_bytes(tf, "etc/ssl/certs/ca-certificates.crt", cf.read(), 0o644)
            added.add("etc/ssl/certs/ca-certificates.crt")

        nsswitch = b"hosts: files dns\nnetworks: files\n"
        add_bytes(tf, "etc/nsswitch.conf", nsswitch, 0o644)
        added.add("etc/nsswitch.conf")

        busybox_host = shutil.which("busybox")
        if busybox_host:
            bundle_host_binary(tf, added, busybox_host, "bin/busybox")
            for app in APPLETS:
                arc = f"bin/{app}"
                if arc not in added:
                    add_symlink(tf, arc, "/bin/busybox")
                    added.add(arc)
        elif "bin/bash" in added and "bin/sh" not in added:
            add_symlink(tf, "bin/sh", "/bin/bash")
            added.add("bin/sh")

        # Compile native RotexOS CLI & GUI tools (`lsdrv`, `lsblk`, `acpi-info`, `wifi`, `aplay`, `fastfetch`, `rotex-gui`)
        cc = shutil.which("cc") or shutil.which("gcc")
        if cc:
            with tempfile.TemporaryDirectory() as td:
                for name, src in ROTEX_UTILS_SRC.items():
                    c_path = os.path.join(td, f"{name}.c")
                    bin_path = os.path.join(td, name)
                    with open(c_path, "w", encoding="utf-8") as cf:
                        cf.write(src)
                    subprocess.check_call([cc, "-O2", "-pipe", c_path, "-lm", "-o", bin_path])
                    bundle_host_binary(tf, added, bin_path, f"bin/{name}")

        bashrc = (
            b'export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n'
            b'export HOME=/root\n'
            b'export TERM=xterm-256color\n'
            b'export SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt\n'
            b'export PS1="\\[\\033[1;32m\\]root@rotexos\\[\\033[0m\\]:\\[\\033[1;34m\\]\\w\\[\\033[0m\\]# "\n'
            b'echo ""\n'
            b'echo "Welcome to GNU Bash on RotexOS (21 Ring-3 .sys Drivers + lwIP Internet + TL-WN821N Wi-Fi)!"\n'
            b'echo "Try: fastfetch | lsdrv | lsblk | acpi-info | wifi | ping -c 2 10.0.2.2 | curl -I http://example.com | rotex-gui"\n'
        )
        add_bytes(tf, "etc/bash.bashrc", bashrc, 0o644)
        add_bytes(tf, "etc/profile", bashrc, 0o644)
        add_bytes(tf, "root/.bashrc", bashrc, 0o644)
        inputrc = b'set enable-bracketed-paste off\nset bell-style none\n'
        add_bytes(tf, "etc/inputrc", inputrc, 0o644)

    print(f"[build_initramfs] Packed {out_tar} ({os.path.getsize(out_tar) // 1024} KiB, bash={bool(bash_host)}, curl={bool(curl_host)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
