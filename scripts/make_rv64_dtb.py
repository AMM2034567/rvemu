#!/usr/bin/env python3
"""Generate a minimal spec-compliant Flattened Device Tree (.dtb) for rv64emu.

Matches our QEMU virt-compatible RV64IMAC + Sv39 + PLIC + CLINT + 8250 UART +
virtio-mmio v2 memory map with zero external tools (no dtc needed).
"""

import argparse
import os
import struct

FDT_MAGIC = 0xD00DFEED
FDT_VERSION = 17
FDT_LAST_COMP_VERSION = 16
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_END = 9


class FdtBuilder:
    def __init__(self) -> None:
        self.struct_buf = bytearray()
        self.strings_buf = bytearray()
        self.string_offsets: dict[str, int] = {}

    def _align4(self, buf: bytearray) -> None:
        rem = len(buf) % 4
        if rem:
            buf.extend(b"\x00" * (4 - rem))

    def _str_offset(self, name: str) -> int:
        if name not in self.string_offsets:
            self.string_offsets[name] = len(self.strings_buf)
            self.strings_buf.extend(name.encode("ascii") + b"\x00")
        return self.string_offsets[name]

    def begin_node(self, name: str) -> None:
        self.struct_buf.extend(struct.pack(">I", FDT_BEGIN_NODE))
        self.struct_buf.extend(name.encode("ascii") + b"\x00")
        self._align4(self.struct_buf)

    def end_node(self) -> None:
        self.struct_buf.extend(struct.pack(">I", FDT_END_NODE))

    def prop(self, name: str, data: bytes) -> None:
        off = self._str_offset(name)
        self.struct_buf.extend(struct.pack(">III", FDT_PROP, len(data), off))
        self.struct_buf.extend(data)
        self._align4(self.struct_buf)

    def prop_empty(self, name: str) -> None:
        self.prop(name, b"")

    def prop_u32(self, name: str, *vals: int) -> None:
        self.prop(name, struct.pack(">" + "I" * len(vals), *vals))

    def prop_str(self, name: str, *vals: str) -> None:
        self.prop(name, b"".join(v.encode("ascii") + b"\x00" for v in vals))

    def build(self) -> bytes:
        self.struct_buf.extend(struct.pack(">I", FDT_END))
        header_size = 40
        mem_rsv_off = header_size
        mem_rsv = b"\x00" * 16  # Empty reserve map terminator
        dt_struct_off = mem_rsv_off + len(mem_rsv)
        dt_strings_off = dt_struct_off + len(self.struct_buf)
        total_size = dt_strings_off + len(self.strings_buf)

        header = struct.pack(
            ">IIIIIIIIII",
            FDT_MAGIC,
            total_size,
            dt_struct_off,
            dt_strings_off,
            mem_rsv_off,
            FDT_VERSION,
            FDT_LAST_COMP_VERSION,
            0,  # boot_cpuid_phys
            len(self.strings_buf),
            len(self.struct_buf),
        )
        return header + mem_rsv + bytes(self.struct_buf) + bytes(self.strings_buf)


def build_rv64_virt_dtb(ram_mb: int, bootargs: str, isa: str, initrd_start: int = 0, initrd_end: int = 0) -> bytes:
    ram_size = ram_mb * 1024 * 1024
    # Leave 64 KiB at the top of RAM for DTB
    usable_ram = ram_size - 0x10000

    f = FdtBuilder()
    f.begin_node("")
    f.prop_u32("#address-cells", 2)
    f.prop_u32("#size-cells", 2)
    f.prop_str("compatible", "riscv-virtio")
    f.prop_str("model", "riscv-virtio,rv64emu")

    f.begin_node("chosen")
    f.prop_str("bootargs", bootargs)
    f.prop_str("stdout-path", "/soc/serial@10000000")
    if initrd_end > initrd_start:
        f.prop_u32("linux,initrd-start", initrd_start >> 32, initrd_start & 0xFFFFFFFF)
        f.prop_u32("linux,initrd-end", initrd_end >> 32, initrd_end & 0xFFFFFFFF)
    f.end_node()

    f.begin_node("memory@80000000")
    f.prop_str("device_type", "memory")
    f.prop_u32("reg", 0, 0x80000000, usable_ram >> 32, usable_ram & 0xFFFFFFFF)
    f.end_node()

    f.begin_node("cpus")
    f.prop_u32("#address-cells", 1)
    f.prop_u32("#size-cells", 0)
    f.prop_u32("timebase-frequency", 10_000_000)

    f.begin_node("cpu@0")
    f.prop_str("device_type", "cpu")
    f.prop_u32("reg", 0)
    f.prop_str("status", "okay")
    f.prop_str("compatible", "riscv")
    f.prop_str("riscv,isa", isa)
    f.prop_str("mmu-type", "riscv,sv39")

    f.begin_node("interrupt-controller")
    f.prop_u32("#interrupt-cells", 1)
    f.prop_empty("interrupt-controller")
    f.prop_str("compatible", "riscv,cpu-intc")
    f.prop_u32("phandle", 1)
    f.end_node()
    f.end_node()
    f.end_node()

    f.begin_node("soc")
    f.prop_u32("#address-cells", 2)
    f.prop_u32("#size-cells", 2)
    f.prop_str("compatible", "simple-bus")
    f.prop_empty("ranges")

    f.begin_node("syscon@100000")
    f.prop_str("compatible", "sifive,test0", "syscon")
    f.prop_u32("reg", 0, 0x00100000, 0, 0x1000)
    f.prop_u32("phandle", 3)
    f.end_node()

    f.begin_node("poweroff")
    f.prop_str("compatible", "syscon-poweroff")
    f.prop_u32("regmap", 3)
    f.prop_u32("offset", 0)
    f.prop_u32("value", 0x5555)
    f.end_node()

    f.begin_node("reboot")
    f.prop_str("compatible", "syscon-reboot")
    f.prop_u32("regmap", 3)
    f.prop_u32("offset", 0)
    f.prop_u32("value", 0x7777)
    f.end_node()

    f.begin_node("clint@2000000")
    f.prop_str("compatible", "sifive,clint0", "riscv,clint0")
    f.prop_u32("reg", 0, 0x02000000, 0, 0x10000)
    f.prop_u32("interrupts-extended", 1, 3, 1, 7)
    f.end_node()

    f.begin_node("plic@c000000")
    f.prop_u32("#interrupt-cells", 1)
    f.prop_empty("interrupt-controller")
    f.prop_str("compatible", "sifive,plic-1.0.0", "riscv,plic0")
    f.prop_u32("reg", 0, 0x0C000000, 0, 0x400000)
    f.prop_u32("riscv,ndev", 31)
    f.prop_u32("interrupts-extended", 1, 11, 1, 9)
    f.prop_u32("phandle", 2)
    f.end_node()

    f.begin_node("serial@10000000")
    f.prop_str("compatible", "ns16550a")
    f.prop_u32("reg", 0, 0x10000000, 0, 0x100)
    f.prop_u32("clock-frequency", 3_686_400)
    f.prop_u32("interrupt-parent", 2)
    f.prop_u32("interrupts", 10)
    f.end_node()

    f.begin_node("virtio_mmio@10001000")
    f.prop_str("compatible", "virtio,mmio")
    f.prop_u32("reg", 0, 0x10001000, 0, 0x1000)
    f.prop_u32("interrupt-parent", 2)
    f.prop_u32("interrupts", 1)
    f.end_node()

    f.end_node()  # soc
    f.end_node()  # root
    return f.build()


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate virt.dtb for rv64emu")
    parser.add_argument("--ram-mb", type=int, default=128, help="Guest RAM in MiB (default: 128)")
    parser.add_argument("--isa", default="rv64imafdc", help="riscv,isa string (default: rv64imafdc)")
    parser.add_argument(
        "--bootargs",
        default="console=ttyS0 earlycon=sbi root=/dev/vda rw",
        help="Kernel command line",
    )
    parser.add_argument("--initrd-start", type=lambda x: int(x, 0), default=0, help="Initrd start physical address")
    parser.add_argument("--initrd-end", type=lambda x: int(x, 0), default=0, help="Initrd end physical address")
    parser.add_argument("-o", "--output", default="images/rv64/virt.dtb", help="Output .dtb path")
    args = parser.parse_args()

    out_dir = os.path.dirname(args.output)
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    dtb = build_rv64_virt_dtb(args.ram_mb, args.bootargs, args.isa, args.initrd_start, args.initrd_end)
    with open(args.output, "wb") as fp:
        fp.write(dtb)
    print(f"Wrote {args.output} ({len(dtb)} bytes, ram={args.ram_mb} MiB, isa={args.isa})")


if __name__ == "__main__":
    main()
