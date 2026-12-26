#!/usr/bin/env python3
"""Inspect an ISO 9660 image (with Rock Ridge NM names) and its /boot/ assets."""

import argparse
import os
import struct


def read_sector(fp, lba: int, count: int = 1) -> bytes:
    fp.seek(lba * 2048)
    return fp.read(count * 2048)


def parse_dir_entries(fp, lba: int, size: int) -> list[dict]:
    data = read_sector(fp, lba, (size + 2047) // 2048)[:size]
    entries = []
    off = 0
    while off < len(data):
        rec_len = data[off]
        if rec_len == 0:
            # Skip to next 2048-byte sector
            next_sec = ((off // 2048) + 1) * 2048
            if next_sec <= off:
                break
            off = next_sec
            continue
        rec = data[off : off + rec_len]
        ext_lba = struct.unpack("<I", rec[2:6])[0]
        ext_len = struct.unpack("<I", rec[10:14])[0]
        flags = rec[25]
        name_len = rec[32]
        raw_name = rec[33 : 33 + name_len]
        if raw_name in (b"\x00", b"\x01"):
            off += rec_len
            continue

        # Parse System Use area for Rock Ridge NM entries
        su_off = 33 + name_len + (1 if name_len % 2 == 0 else 0)
        rr_name = bytearray()
        while su_off + 4 <= len(rec):
            sig = rec[su_off : su_off + 2]
            slen = rec[su_off + 2]
            if slen < 4 or su_off + slen > len(rec):
                break
            if sig == b"NM":
                rr_name.extend(rec[su_off + 5 : su_off + slen])
            su_off += slen

        if rr_name:
            name = rr_name.decode("utf-8", errors="replace")
        else:
            name = raw_name.decode("ascii", errors="replace").split(";")[0]

        entries.append(
            {
                "name": name,
                "lba": ext_lba,
                "size": ext_len,
                "is_dir": (flags & 2) != 0,
            }
        )
        off += rec_len
    return entries


def read_file(fp, lba: int, size: int) -> bytes:
    fp.seek(lba * 2048)
    return fp.read(size)


def detect_kernel_format(hdr: bytes) -> str:
    if len(hdr) >= 64 and hdr[56:60] == b"RSC\x05":
        return "raw RISC-V Image (RSC\\x05)"
    if len(hdr) >= 64 and hdr[48:56] == b"RISCV\x00\x00\x00":
        return "raw RISC-V Image (RISCV)"
    if len(hdr) >= 2 and hdr[0:2] == b"\x1f\x8b":
        return "gzip stream"
    if len(hdr) >= 32 and hdr[4:8] == b"zimg":
        comp = hdr[24:32].split(b"\x00")[0].decode("ascii", "replace")
        poff, psize = struct.unpack("<II", hdr[8:16])
        return f"Linux EFI zboot (comp={comp!r}, off=0x{poff:x}, size=0x{psize:x})"
    if len(hdr) >= 2 and hdr[0:2] == b"MZ":
        return "PE/EFI stub image (MZ)"
    return f"unknown ({hdr[:16].hex()})"


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("iso")
    ap.add_argument("--extract-dir", help="Extract /boot kernel and initramfs into this directory")
    args = ap.parse_args()

    with open(args.iso, "rb") as fp:
        pvd = read_sector(fp, 16)
        if pvd[1:6] != b"CD001":
            raise SystemExit("Not a valid ISO 9660 image")
        vol_id = pvd[40:72].decode("ascii", "replace").strip()
        root_rec = pvd[156:190]
        root_lba = struct.unpack("<I", root_rec[2:6])[0]
        root_len = struct.unpack("<I", root_rec[10:14])[0]
        print(f"Volume ID: {vol_id!r}")

        def walk(lba: int, size: int, prefix: str = "", depth: int = 0) -> list[dict]:
            out = []
            for e in parse_dir_entries(fp, lba, size):
                full = f"{prefix}/{e['name']}"
                e["path"] = full
                out.append(e)
                if e["is_dir"] and depth < 3 and (prefix == "" or prefix.startswith("/boot")):
                    out.extend(walk(e["lba"], e["size"], full, depth + 1))
            return out

        items = walk(root_lba, root_len)
        for it in items:
            tag = "DIR " if it["is_dir"] else "FILE"
            print(f"  {tag} {it['size']:>10}  {it['path']}")

        if args.extract_dir:
            os.makedirs(args.extract_dir, exist_ok=True)

        for it in items:
            if it["is_dir"]:
                continue
            low = it["path"].lower()
            if "vmlinuz" in low or low.endswith("/image"):
                hdr = read_file(fp, it["lba"], min(128, it["size"]))
                print(f"\nKernel {it['path']}: {detect_kernel_format(hdr)}")
                if args.extract_dir:
                    out_p = os.path.join(args.extract_dir, os.path.basename(it["path"]))
                    with open(out_p, "wb") as o:
                        o.write(read_file(fp, it["lba"], it["size"]))
                    print(f"  -> extracted to {out_p}")
            elif "initramfs" in low or "initrd" in low:
                hdr = read_file(fp, it["lba"], min(16, it["size"]))
                print(f"Initrd {it['path']}: {it['size']} bytes, magic={hdr[:8].hex()}")
                if args.extract_dir:
                    out_p = os.path.join(args.extract_dir, os.path.basename(it["path"]))
                    with open(out_p, "wb") as o:
                        o.write(read_file(fp, it["lba"], it["size"]))
                    print(f"  -> extracted to {out_p}")
            elif low.endswith("grub.cfg") or low.endswith("extlinux.conf"):
                txt = read_file(fp, it["lba"], it["size"]).decode("utf-8", "replace")
                print(f"\n--- {it['path']} ---\n{txt.strip()}")


if __name__ == "__main__":
    main()
