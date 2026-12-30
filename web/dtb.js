/* Pure-JS Flattened Device Tree (FDT/DTB) builder matching rv64emu's QEMU virt memory map. */

(function (globalScope) {
  const FDT_MAGIC = 0xd00dfeed;
  const FDT_VERSION = 17;
  const FDT_LAST_COMP_VERSION = 16;
  const FDT_BEGIN_NODE = 1;
  const FDT_END_NODE = 2;
  const FDT_PROP = 3;
  const FDT_END = 9;

  const textEncoder = new TextEncoder();

  class FdtBuilder {
    constructor() {
      this.structBytes = [];
      this.stringBytes = [];
      this.stringOffsets = new Map();
    }

    _pushU32(arr, val) {
      const v = val >>> 0;
      arr.push((v >>> 24) & 0xff, (v >>> 16) & 0xff, (v >>> 8) & 0xff, v & 0xff);
    }

    _align4(arr) {
      while (arr.length % 4 !== 0) arr.push(0);
    }

    _strOffset(name) {
      if (this.stringOffsets.has(name)) return this.stringOffsets.get(name);
      const off = this.stringBytes.length;
      const enc = textEncoder.encode(name);
      for (let i = 0; i < enc.length; i++) this.stringBytes.push(enc[i]);
      this.stringBytes.push(0);
      this.stringOffsets.set(name, off);
      return off;
    }

    beginNode(name) {
      this._pushU32(this.structBytes, FDT_BEGIN_NODE);
      const enc = textEncoder.encode(name);
      for (let i = 0; i < enc.length; i++) this.structBytes.push(enc[i]);
      this.structBytes.push(0);
      this._align4(this.structBytes);
    }

    endNode() {
      this._pushU32(this.structBytes, FDT_END_NODE);
    }

    prop(name, bytes) {
      const off = this._strOffset(name);
      this._pushU32(this.structBytes, FDT_PROP);
      this._pushU32(this.structBytes, bytes.length);
      this._pushU32(this.structBytes, off);
      for (let i = 0; i < bytes.length; i++) this.structBytes.push(bytes[i]);
      this._align4(this.structBytes);
    }

    propEmpty(name) {
      this.prop(name, []);
    }

    propU32(name, ...vals) {
      const b = [];
      for (const v of vals) this._pushU32(b, v);
      this.prop(name, b);
    }

    propStr(name, ...vals) {
      const b = [];
      for (const s of vals) {
        const enc = textEncoder.encode(s);
        for (let i = 0; i < enc.length; i++) b.push(enc[i]);
        b.push(0);
      }
      this.prop(name, b);
    }

    build() {
      this._pushU32(this.structBytes, FDT_END);
      const headerSize = 40;
      const memRsvOff = headerSize;
      const memRsvSize = 16;
      const dtStructOff = memRsvOff + memRsvSize;
      const dtStringsOff = dtStructOff + this.structBytes.length;
      const totalSize = dtStringsOff + this.stringBytes.length;

      const header = [];
      this._pushU32(header, FDT_MAGIC);
      this._pushU32(header, totalSize);
      this._pushU32(header, dtStructOff);
      this._pushU32(header, dtStringsOff);
      this._pushU32(header, memRsvOff);
      this._pushU32(header, FDT_VERSION);
      this._pushU32(header, FDT_LAST_COMP_VERSION);
      this._pushU32(header, 0);
      this._pushU32(header, this.stringBytes.length);
      this._pushU32(header, this.structBytes.length);

      const out = new Uint8Array(totalSize);
      out.set(header, 0);
      out.set(this.structBytes, dtStructOff);
      out.set(this.stringBytes, dtStringsOff);
      return out;
    }
  }

  function buildRv64VirtDtb({
    ramMb = 256,
    isa = "rv64imafdc",
    bootargs = "console=ttyS0",
    initrdStart = 0,
    initrdEnd = 0,
    enableBlk1 = true,
    enableBlk2 = false,
    enableNet = false,
    enableFb = false,
    enableInput = false,
    enableGpu = false,
    enableRtc = false,
    rngSeed = null,
    fbWidth = 800,
    fbHeight = 600,
  } = {}) {
    const ramSize = ramMb * 1024 * 1024;
    // Leave 64 KiB at the top of RAM for DTB
    const usableRam = ramSize - 0x10000;

    const f = new FdtBuilder();
    f.beginNode("");
    f.propU32("#address-cells", 2);
    f.propU32("#size-cells", 2);
    f.propStr("compatible", "riscv-virtio");
    f.propStr("model", "riscv-virtio,rv64emu");

    f.beginNode("chosen");
    f.propStr("bootargs", bootargs);
    f.propStr("stdout-path", "/soc/serial@10000000");
    if (rngSeed && rngSeed.length > 0) {
      f.prop("rng-seed", rngSeed);
    }
    if (initrdEnd > initrdStart) {
      f.propU32("linux,initrd-start", Math.floor(initrdStart / 4294967296), initrdStart >>> 0);
      f.propU32("linux,initrd-end", Math.floor(initrdEnd / 4294967296), initrdEnd >>> 0);
    }
    if (enableFb) {
      f.propU32("#address-cells", 2);
      f.propU32("#size-cells", 2);
      f.propEmpty("ranges");
      f.beginNode("framebuffer@40000000");
      f.propStr("compatible", "simple-framebuffer");
      f.propU32("reg", 0, 0x40000000, 0, 0x00400000);
      f.propU32("width", fbWidth);
      f.propU32("height", fbHeight);
      f.propU32("stride", fbWidth * 4);
      f.propStr("format", "a8r8g8b8");
      f.endNode();
    }
    f.endNode();

    f.beginNode("memory@80000000");
    f.propStr("device_type", "memory");
    f.propU32("reg", 0, 0x80000000, Math.floor(usableRam / 4294967296), usableRam >>> 0);
    f.endNode();

    f.beginNode("cpus");
    f.propU32("#address-cells", 1);
    f.propU32("#size-cells", 0);
    f.propU32("timebase-frequency", 10_000_000);

    f.beginNode("cpu@0");
    f.propStr("device_type", "cpu");
    f.propU32("reg", 0);
    f.propStr("status", "okay");
    f.propStr("compatible", "riscv");
    f.propStr("riscv,isa", isa);
    f.propStr("riscv,isa-base", "rv64i");
    f.propStr("riscv,isa-extensions", "i", "m", "a", "f", "d", "c", "zicsr", "zifencei");
    f.propStr("mmu-type", "riscv,sv39");

    f.beginNode("interrupt-controller");
    f.propU32("#interrupt-cells", 1);
    f.propEmpty("interrupt-controller");
    f.propStr("compatible", "riscv,cpu-intc");
    f.propU32("phandle", 1);
    f.endNode();
    f.endNode();
    f.endNode();

    f.beginNode("soc");
    f.propU32("#address-cells", 2);
    f.propU32("#size-cells", 2);
    f.propStr("compatible", "simple-bus");
    f.propEmpty("ranges");

    f.beginNode("syscon@100000");
    f.propStr("compatible", "sifive,test0", "syscon");
    f.propU32("reg", 0, 0x00100000, 0, 0x1000);
    f.propU32("phandle", 3);
    f.endNode();

    f.beginNode("poweroff");
    f.propStr("compatible", "syscon-poweroff");
    f.propU32("regmap", 3);
    f.propU32("offset", 0);
    f.propU32("value", 0x5555);
    f.endNode();

    f.beginNode("reboot");
    f.propStr("compatible", "syscon-reboot");
    f.propU32("regmap", 3);
    f.propU32("offset", 0);
    f.propU32("value", 0x7777);
    f.endNode();

    if (enableRtc) {
      f.beginNode("rtc@101000");
      f.propStr("compatible", "google,goldfish-rtc");
      f.propU32("reg", 0, 0x00101000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 11);
      f.endNode();
    }

    f.beginNode("clint@2000000");
    f.propStr("compatible", "sifive,clint0", "riscv,clint0");
    f.propU32("reg", 0, 0x02000000, 0, 0x10000);
    f.propU32("interrupts-extended", 1, 3, 1, 7);
    f.endNode();

    f.beginNode("plic@c000000");
    f.propU32("#interrupt-cells", 1);
    f.propEmpty("interrupt-controller");
    f.propStr("compatible", "sifive,plic-1.0.0", "riscv,plic0");
    f.propU32("reg", 0, 0x0c000000, 0, 0x400000);
    f.propU32("riscv,ndev", 31);
    f.propU32("interrupts-extended", 1, 11, 1, 9);
    f.propU32("phandle", 2);
    f.endNode();

    f.beginNode("serial@10000000");
    f.propStr("compatible", "ns16550a");
    f.propU32("reg", 0, 0x10000000, 0, 0x100);
    f.propU32("clock-frequency", 3_686_400);
    f.propU32("interrupt-parent", 2);
    f.propU32("interrupts", 10);
    f.endNode();

    if (enableBlk1) {
      f.beginNode("virtio_mmio@10001000");
      f.propStr("compatible", "virtio,mmio");
      f.propU32("reg", 0, 0x10001000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 1);
      f.endNode();
    }

    if (enableBlk2) {
      f.beginNode("virtio_mmio@10002000");
      f.propStr("compatible", "virtio,mmio");
      f.propU32("reg", 0, 0x10002000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 2);
      f.endNode();
    }

    if (enableNet) {
      f.beginNode("virtio_mmio@10003000");
      f.propStr("compatible", "virtio,mmio");
      f.propU32("reg", 0, 0x10003000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 3);
      f.endNode();
    }

    if (enableInput) {
      f.beginNode("virtio_mmio@10004000");
      f.propStr("compatible", "virtio,mmio");
      f.propU32("reg", 0, 0x10004000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 4);
      f.endNode();

      f.beginNode("virtio_mmio@10005000");
      f.propStr("compatible", "virtio,mmio");
      f.propU32("reg", 0, 0x10005000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 5);
      f.endNode();
    }

    if (enableGpu) {
      f.beginNode("virtio_mmio@10006000");
      f.propStr("compatible", "virtio,mmio");
      f.propU32("reg", 0, 0x10006000, 0, 0x1000);
      f.propU32("interrupt-parent", 2);
      f.propU32("interrupts", 6);
      f.endNode();
    }

    f.endNode(); // soc
    f.endNode(); // root
    return f.build();
  }

  globalScope.rvemuDtb = { buildRv64VirtDtb };
})(typeof self !== "undefined" ? self : globalThis);
