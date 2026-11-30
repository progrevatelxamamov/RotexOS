#!/usr/bin/env python3
"""
Packs the host's `/bin/bash` (or `/usr/bin/bash`) + its dynamic linker & shared
libraries (`ldd /bin/bash`), plus static `/usr/bin/busybox` (if installed), into
an uncompressed POSIX USTAR initramfs archive (`initramfs.tar`) for RotexOS!
"""

import io
import os
import re
import shutil
import subprocess
import sys
import tarfile

APPLETS = [
    "sh", "ash", "ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir", "ln", "chmod",
    "echo", "printf", "pwd", "uname", "ps", "kill", "dmesg", "mount", "umount",
    "df", "du", "free", "top", "grep", "sed", "awk", "head", "tail", "wc",
    "find", "sort", "uniq", "cut", "tr", "sleep", "date", "clear", "env", "id",
    "whoami", "hostname", "ifconfig", "ip", "ping", "vi", "hexdump", "poweroff", "reboot",
]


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
                # Also mirror into `/lib/<soname>` & `/lib64/<soname>` so both Debian and Arch paths work
                soname = line.split("=>", 1)[0].strip()
                if soname and "/" not in soname:
                    deps[f"/lib/{soname}"] = os.path.realpath(parts[0])
                    deps[f"/usr/lib/{soname}"] = os.path.realpath(parts[0])
        else:
            m = re.match(r"^(/\S+)", line)
            if m and os.path.isfile(m.group(1)):
                guest = m.group(1)
                deps[guest] = os.path.realpath(guest)
    return deps


def main() -> int:
    out_tar = sys.argv[1] if len(sys.argv) > 1 else "initramfs.tar"
    added: set[str] = set()

    with tarfile.open(out_tar, "w", format=tarfile.USTAR_FORMAT) as tf:
        for d in ["bin", "sbin", "usr", "usr/bin", "usr/lib", "lib", "lib64", "lib/x86_64-linux-gnu", "etc", "root"]:
            add_dir(tf, d)
            added.add(d)

        bash_host = shutil.which("bash") or ("/bin/bash" if os.path.isfile("/bin/bash") else None)
        if bash_host and os.path.isfile(bash_host):
            with open(bash_host, "rb") as f:
                bash_bytes = f.read()
            add_bytes(tf, "bin/bash", bash_bytes, 0o755)
            added.add("bin/bash")
            add_symlink(tf, "usr/bin/bash", "/bin/bash")
            added.add("usr/bin/bash")

            for guest_path, real_file in sorted(collect_ldd_deps(bash_host).items()):
                arc = guest_path.lstrip("/")
                parent = os.path.dirname(arc)
                if parent and parent not in added:
                    add_dir(tf, parent)
                    added.add(parent)
                if arc not in added and os.path.isfile(real_file):
                    with open(real_file, "rb") as rf:
                        add_bytes(tf, arc, rf.read(), 0o755)
                    added.add(arc)

        busybox_host = shutil.which("busybox")
        if busybox_host and os.path.isfile(busybox_host):
            # Only bundle busybox directly if it's static or alongside its libs
            with open(busybox_host, "rb") as f:
                bb_bytes = f.read()
            add_bytes(tf, "bin/busybox", bb_bytes, 0o755)
            added.add("bin/busybox")
            for guest_path, real_file in sorted(collect_ldd_deps(busybox_host).items()):
                arc = guest_path.lstrip("/")
                if arc not in added and os.path.isfile(real_file):
                    with open(real_file, "rb") as rf:
                        add_bytes(tf, arc, rf.read(), 0o755)
                    added.add(arc)
            for app in APPLETS:
                arc = f"bin/{app}"
                if arc not in added:
                    add_symlink(tf, arc, "/bin/busybox")
                    added.add(arc)
        elif "bin/bash" in added and "bin/sh" not in added:
            add_symlink(tf, "bin/sh", "/bin/bash")
            added.add("bin/sh")

        bashrc = (
            b'export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n'
            b'export HOME=/root\n'
            b'export TERM=xterm-256color\n'
            b'export PS1="\\[\\033[1;32m\\]root@rotexos\\[\\033[0m\\]:\\[\\033[1;34m\\]\\w\\[\\033[0m\\]# "\n'
            b'echo ""\n'
            b'echo "Welcome to GNU Bash on RotexOS (Ring-3 .sys Cauldron + uACPI + libpayload USB)!"\n'
        )
        add_bytes(tf, "etc/bash.bashrc", bashrc, 0o644)
        add_bytes(tf, "etc/profile", bashrc, 0o644)
        add_bytes(tf, "root/.bashrc", bashrc, 0o644)
        inputrc = b'set enable-bracketed-paste off\nset bell-style none\n'
        add_bytes(tf, "etc/inputrc", inputrc, 0o644)

    print(f"[build_initramfs] Packed {out_tar} ({os.path.getsize(out_tar) // 1024} KiB, bash={bool(bash_host)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
