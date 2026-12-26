#!/usr/bin/env python3
"""Convert an Alpine riscv64 minirootfs tar.gz into a Linux newc initramfs (.cpio.gz).

Pure Python stdlib (no WSL/cpio/fakeroot required). Preserves symlinks, modes,
and injects a minimal /init that mounts /proc, /sys, /dev and execs /bin/sh.
"""

import argparse
import gzip
import os
import stat
import tarfile

INIT_SCRIPT = b"""#!/bin/sh
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
mount -t proc proc /proc 2>/dev/null
mount -t sysfs sysfs /sys 2>/dev/null
mount -t devtmpfs devtmpfs /dev 2>/dev/null
mkdir -p /dev/pts /dev/shm /run /tmp
mount -t devpts devpts /dev/pts 2>/dev/null
hostname alpine-rv64 2>/dev/null
[ -f /etc/os-release ] && . /etc/os-release
echo ""
echo "Welcome to ${PRETTY_NAME:-Alpine Linux} (riscv64 / rv64gc) on rvemu!"
echo ""
exec /bin/sh -l
"""


def align4(n: int) -> bytes:
    rem = n % 4
    return b"\x00" * (4 - rem) if rem else b""


def write_newc_entry(out, name: str, mode: int, data: bytes, ino: int, nlink: int = 1, uid: int = 0, gid: int = 0) -> None:
    name_b = name.encode("utf-8") + b"\x00"
    header = (
        f"070701"
        f"{ino:08x}"
        f"{mode:08x}"
        f"{uid:08x}"
        f"{gid:08x}"
        f"{nlink:08x}"
        f"{0:08x}"
        f"{len(data):08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{0:08x}"
        f"{len(name_b):08x}"
        f"{0:08x}"
    ).encode("ascii")
    out.write(header)
    out.write(name_b)
    out.write(align4(len(header) + len(name_b)))
    if data:
        out.write(data)
        out.write(align4(len(data)))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("input_tar", help="Path to alpine-minirootfs-*.tar.gz")
    ap.add_argument("-o", "--output", required=True, help="Output .cpio.gz path")
    ap.add_argument("--uncompressed", action="store_true", help="Write raw .cpio instead of .cpio.gz")
    args = ap.parse_args()

    out_dir = os.path.dirname(args.output)
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)

    # First pass: read all members so hardlinks can resolve cleanly
    seen_names: set[str] = set()
    reg_contents: dict[str, bytes] = {}
    ino = 1

    opener = (lambda p: open(p, "wb")) if args.uncompressed else (lambda p: gzip.open(p, "wb", compresslevel=6))
    with tarfile.open(args.input_tar, "r:*") as tf, opener(args.output) as out:
        for m in tf.getmembers():
            name = m.name.lstrip("./")
            if not name or name == ".":
                continue
            if name == "init":
                continue  # Replaced by our minimal /init below
            if name in seen_names:
                continue
            seen_names.add(name)

            perm = m.mode & 0o7777
            if m.isdir():
                write_newc_entry(out, name, stat.S_IFDIR | perm, b"", ino, nlink=2, uid=m.uid, gid=m.gid)
            elif m.issym():
                target = m.linkname.encode("utf-8")
                write_newc_entry(out, name, stat.S_IFLNK | 0o777, target, ino, uid=m.uid, gid=m.gid)
            elif m.islnk():
                target_name = m.linkname.lstrip("./")
                data = reg_contents.get(target_name, b"")
                write_newc_entry(out, name, stat.S_IFREG | (perm or 0o755), data, ino, uid=m.uid, gid=m.gid)
                reg_contents[name] = data
            elif m.isfile():
                fobj = tf.extractfile(m)
                data = fobj.read() if fobj else b""
                write_newc_entry(out, name, stat.S_IFREG | perm, data, ino, uid=m.uid, gid=m.gid)
                reg_contents[name] = data
            else:
                continue
            ino += 1

        # Inject /init script
        write_newc_entry(out, "init", stat.S_IFREG | 0o755, INIT_SCRIPT, ino)
        ino += 1
        # End-of-archive trailer
        write_newc_entry(out, "TRAILER!!!", 0, b"", 0)
        if args.uncompressed:
            rem = out.tell() % 512
            if rem:
                out.write(b"\x00" * (512 - rem))

    print(f"Wrote {args.output} ({os.path.getsize(args.output)} bytes, {ino - 1} entries)")


if __name__ == "__main__":
    main()
