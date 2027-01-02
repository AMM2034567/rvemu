/* Pure-JS zero-dependency RV64IM(C) -> WebAssembly dynamic binary translator (Phase 3B).
 * Compiles hot basic blocks, tight self-loops, and trace+side-exit loops into standalone
 * Wasm modules sharing rv64emu.wasm's WebAssembly.Memory, with exact C-interpreter fallback. */
(function (root) {
  "use strict";

  const MAX_BLOCK_INSNS = 64;
  const MAX_BLOCKS = 512;
  const MAX_BLACKLIST = 4096;
  const MAX_SIDE_EXITS = 4;
  const MIN_BLOCK_INSNS = 2;
  const PROFIT_CHECK_RUNS = 64;
  const MIN_AVG_INSNS = 160;

  /* --- Minimal Wasm binary emitter --- */
  function uleb(out, v) {
    v >>>= 0;
    do {
      let b = v & 0x7f;
      v >>>= 7;
      if (v !== 0) b |= 0x80;
      out.push(b);
    } while (v !== 0);
  }

  function sleb32(out, v) {
    v |= 0;
    for (;;) {
      let b = v & 0x7f;
      v >>= 7;
      if ((v === 0 && (b & 0x40) === 0) || (v === -1 && (b & 0x40) !== 0)) {
        out.push(b);
        return;
      }
      out.push(b | 0x80);
    }
  }

  function sleb64(out, v) {
    let x = BigInt.asIntN(64, v);
    for (;;) {
      let b = Number(x & 0x7fn);
      x >>= 7n;
      if ((x === 0n && (b & 0x40) === 0) || (x === -1n && (b & 0x40) !== 0)) {
        out.push(b);
        return;
      }
      out.push(b | 0x80);
    }
  }

  function section(id, body) {
    const out = [id];
    uleb(out, body.length);
    for (let i = 0; i < body.length; i++) out.push(body[i]);
    return out;
  }

  function strBytes(s) {
    const out = [s.length];
    for (let i = 0; i < s.length; i++) out.push(s.charCodeAt(i));
    return out;
  }

  const W = {
    I32: 0x7f, I64: 0x7e, VOID: 0x40,
    BLOCK: 0x02, LOOP: 0x03, IF: 0x04, ELSE: 0x05, END: 0x0b,
    BR: 0x0c, BR_IF: 0x0d, RET: 0x0f,
    LOCAL_GET: 0x20, LOCAL_SET: 0x21, LOCAL_TEE: 0x22,
    I32_LOAD: 0x28, I64_LOAD: 0x29,
    I32_LOAD8_S: 0x2c, I32_LOAD8_U: 0x2d,
    I32_LOAD16_S: 0x2e, I32_LOAD16_U: 0x2f,
    I64_LOAD8_S: 0x30, I64_LOAD8_U: 0x31,
    I64_LOAD16_S: 0x32, I64_LOAD16_U: 0x33,
    I64_LOAD32_S: 0x34, I64_LOAD32_U: 0x35,
    I32_STORE: 0x36, I64_STORE: 0x37,
    I64_STORE8: 0x3c, I64_STORE16: 0x3d, I64_STORE32: 0x3e,
    I32_CONST: 0x41, I64_CONST: 0x42,
    I32_EQZ: 0x45, I32_EQ: 0x46, I32_NE: 0x47, I32_LT_S: 0x48, I32_LT_U: 0x49, I32_GT_U: 0x4b, I32_LE_U: 0x4d, I32_GE_S: 0x4e, I32_GE_U: 0x4f,
    I64_EQZ: 0x50, I64_EQ: 0x51, I64_NE: 0x52, I64_LT_S: 0x53, I64_LT_U: 0x54, I64_GE_S: 0x59, I64_GE_U: 0x5a,
    I32_ADD: 0x6a, I32_SUB: 0x6b, I32_MUL: 0x6c, I32_AND: 0x71, I32_OR: 0x72, I32_XOR: 0x73,
    I32_SHL: 0x74, I32_SHR_S: 0x75, I32_SHR_U: 0x76,
    I64_ADD: 0x7c, I64_SUB: 0x7d, I64_MUL: 0x7e, I64_AND: 0x83, I64_OR: 0x84, I64_XOR: 0x85,
    I64_SHL: 0x86, I64_SHR_S: 0x87, I64_SHR_U: 0x88,
    I32_WRAP_I64: 0xa7, I64_EXTEND_I32_S: 0xac, I64_EXTEND_I32_U: 0xad,
  };

  function emitLocalGet(c, idx) { c.push(W.LOCAL_GET); uleb(c, idx); }
  function emitLocalSet(c, idx) { c.push(W.LOCAL_SET); uleb(c, idx); }
  function emitLocalTee(c, idx) { c.push(W.LOCAL_TEE); uleb(c, idx); }
  function emitI32Const(c, v) { c.push(W.I32_CONST); sleb32(c, v); }
  function emitI64Const(c, v) { c.push(W.I64_CONST); sleb64(c, v); }
  function emitMemOp(c, op, align, offset) { c.push(op); uleb(c, align); uleb(c, offset >>> 0); }

  /* --- RV64C decompressor (matches src/rv64/rv64_cpu.c bit-for-bit) --- */
  function mkR(f7, rs2, rs1, f3, rd, op) { return ((f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op) >>> 0; }
  function mkI(imm, rs1, f3, rd, op) { return (((imm & 0xfff) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op) >>> 0; }
  function mkS(imm, rs2, rs1, f3, op) { const u = imm & 0xfff; return (((u >>> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((u & 0x1f) << 7) | op) >>> 0; }
  function mkB(imm, rs2, rs1, f3) { const u = imm | 0; return ((((u >>> 12) & 1) << 31) | (((u >>> 5) & 0x3f) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (((u >>> 1) & 0xf) << 8) | (((u >>> 11) & 1) << 7) | 0x63) >>> 0; }
  function mkJ(imm, rd) { const u = imm | 0; return ((((u >>> 20) & 1) << 31) | (((u >>> 1) & 0x3ff) << 21) | (((u >>> 11) & 1) << 20) | (((u >>> 12) & 0xff) << 12) | (rd << 7) | 0x6f) >>> 0; }

  function decompress16(c) {
    const op = c & 3;
    const f3 = (c >>> 13) & 7;
    const rd = (c >>> 7) & 0x1f;
    const rs2 = (c >>> 2) & 0x1f;
    const rdp = 8 + ((c >>> 2) & 7);
    const rs1p = 8 + ((c >>> 7) & 7);
    if (op === 0) {
      if (f3 === 0) {
        const imm = (((c >>> 5) & 1) << 3) | (((c >>> 6) & 1) << 2) | (((c >>> 7) & 0xf) << 6) | (((c >>> 11) & 3) << 4);
        return imm === 0 ? 0 : mkI(imm, 2, 0, rdp, 0x13);
      }
      if (f3 === 2) return mkI((((c >>> 5) & 1) << 6) | (((c >>> 6) & 1) << 2) | (((c >>> 10) & 7) << 3), rs1p, 2, rdp, 0x03);
      if (f3 === 3) return mkI((((c >>> 5) & 3) << 6) | (((c >>> 10) & 7) << 3), rs1p, 3, rdp, 0x03);
      if (f3 === 6) return mkS((((c >>> 5) & 1) << 6) | (((c >>> 6) & 1) << 2) | (((c >>> 10) & 7) << 3), rdp, rs1p, 2, 0x23);
      if (f3 === 7) return mkS((((c >>> 5) & 3) << 6) | (((c >>> 10) & 7) << 3), rdp, rs1p, 3, 0x23);
      return 0;
    }
    if (op === 1) {
      let imm6 = (((c >>> 12) & 1) << 5) | ((c >>> 2) & 0x1f);
      if (imm6 & 0x20) imm6 |= ~0x3f;
      if (f3 === 0) return mkI(imm6, rd, 0, rd, 0x13);
      if (f3 === 1) return rd === 0 ? 0 : mkI(imm6, rd, 0, rd, 0x1b);
      if (f3 === 2) return mkI(imm6, 0, 0, rd, 0x13);
      if (f3 === 3) {
        if (rd === 2) {
          let imm = (((c >>> 2) & 1) << 5) | (((c >>> 3) & 3) << 7) | (((c >>> 5) & 1) << 6) | (((c >>> 6) & 1) << 4) | (((c >>> 12) & 1) << 9);
          if (imm & 0x200) imm |= ~0x3ff;
          return imm === 0 ? 0 : mkI(imm, 2, 0, 2, 0x13);
        }
        return imm6 === 0 ? 0 : ((((imm6 & 0xfffff) << 12) | (rd << 7) | 0x37) >>> 0);
      }
      if (f3 === 4) {
        const f2 = (c >>> 10) & 3;
        const sh = (((c >>> 12) & 1) << 5) | ((c >>> 2) & 0x1f);
        if (f2 === 0) return mkI(sh, rs1p, 5, rs1p, 0x13);
        if (f2 === 1) return mkI(0x400 | sh, rs1p, 5, rs1p, 0x13);
        if (f2 === 2) return mkI(imm6, rs1p, 7, rs1p, 0x13);
        const f1 = (c >>> 12) & 1;
        const f2b = (c >>> 5) & 3;
        if (f1 === 0) {
          if (f2b === 0) return mkR(0x20, rdp, rs1p, 0, rs1p, 0x33);
          if (f2b === 1) return mkR(0x00, rdp, rs1p, 4, rs1p, 0x33);
          if (f2b === 2) return mkR(0x00, rdp, rs1p, 6, rs1p, 0x33);
          return mkR(0x00, rdp, rs1p, 7, rs1p, 0x33);
        }
        if (f2b === 0) return mkR(0x20, rdp, rs1p, 0, rs1p, 0x3b);
        if (f2b === 1) return mkR(0x00, rdp, rs1p, 0, rs1p, 0x3b);
        return 0;
      }
      if (f3 === 5) {
        let imm = (((c >>> 2) & 1) << 5) | (((c >>> 3) & 7) << 1) | (((c >>> 6) & 1) << 7) | (((c >>> 7) & 1) << 6) |
                  (((c >>> 8) & 1) << 10) | (((c >>> 9) & 3) << 8) | (((c >>> 11) & 1) << 4) | (((c >>> 12) & 1) << 11);
        if (imm & 0x800) imm |= ~0xfff;
        return mkJ(imm, 0);
      }
      let imm = (((c >>> 2) & 1) << 5) | (((c >>> 3) & 3) << 1) | (((c >>> 5) & 3) << 6) | (((c >>> 10) & 3) << 3) | (((c >>> 12) & 1) << 8);
      if (imm & 0x100) imm |= ~0x1ff;
      return mkB(imm, 0, rs1p, f3 === 6 ? 0 : 1);
    }
    if (op === 2) {
      if (f3 === 0) return mkI((((c >>> 12) & 1) << 5) | ((c >>> 2) & 0x1f), rd, 1, rd, 0x13);
      if (f3 === 2) return rd === 0 ? 0 : mkI((((c >>> 2) & 3) << 6) | (((c >>> 4) & 7) << 2) | (((c >>> 12) & 1) << 5), 2, 2, rd, 0x03);
      if (f3 === 3) return rd === 0 ? 0 : mkI((((c >>> 2) & 7) << 6) | (((c >>> 5) & 3) << 3) | (((c >>> 12) & 1) << 5), 2, 3, rd, 0x03);
      if (f3 === 4) {
        if (((c >>> 12) & 1) === 0) return rs2 === 0 ? (rd === 0 ? 0 : mkI(0, rd, 0, 0, 0x67)) : mkR(0, rs2, 0, 0, rd, 0x33);
        if (rs2 === 0) return rd === 0 ? 0 : mkI(0, rd, 0, 1, 0x67);
        return mkR(0, rs2, rd, 0, rd, 0x33);
      }
      if (f3 === 6) return mkS((((c >>> 7) & 3) << 6) | (((c >>> 9) & 0xf) << 2), rs2, 2, 2, 0x23);
      if (f3 === 7) return mkS((((c >>> 7) & 7) << 6) | (((c >>> 10) & 7) << 3), rs2, 2, 3, 0x23);
      return 0;
    }
    return 0;
  }

  function sext(val, bits) {
    return BigInt.asIntN(bits, BigInt(val));
  }
  function immI(insn) { return sext(insn >>> 20, 12); }
  function immS(insn) { return sext(((insn >>> 25) << 5) | ((insn >>> 7) & 0x1f), 12); }
  function immB(insn) {
    const v = (((insn >>> 31) & 1) << 12) | (((insn >>> 7) & 1) << 11) |
              (((insn >>> 25) & 0x3f) << 5) | (((insn >>> 8) & 0xf) << 1);
    return sext(v, 13);
  }
  function immU(insn) { return BigInt((insn & 0xfffff000) | 0); }
  function immJ(insn) {
    const v = (((insn >>> 31) & 1) << 20) | (((insn >>> 12) & 0xff) << 12) |
              (((insn >>> 20) & 1) << 11) | (((insn >>> 21) & 0x3ff) << 1);
    return sext(v, 21);
  }

  function decodeInsn(insn, pc) {
    const opcode = insn & 0x7f;
    const rd = (insn >>> 7) & 0x1f;
    const f3 = (insn >>> 12) & 7;
    const rs1 = (insn >>> 15) & 0x1f;
    const rs2 = (insn >>> 20) & 0x1f;
    const f7 = (insn >>> 25) & 0x7f;
    switch (opcode) {
      case 0x37: return { op: "LUI", rd, imm: immU(insn) };
      case 0x17: return { op: "AUIPC", rd, imm: BigInt.asUintN(64, pc + immU(insn)) };
      case 0x6f: {
        const target = BigInt.asUintN(64, pc + immJ(insn));
        if ((target & 1n) !== 0n) return null;
        return { op: "JAL", rd, target };
      }
      case 0x67:
        if (f3 !== 0) return null;
        return { op: "JALR", rd, rs1, imm: immI(insn) };
      case 0x63: {
        const names = ["BEQ", "BNE", null, null, "BLT", "BGE", "BLTU", "BGEU"];
        const name = names[f3];
        if (!name) return null;
        const target = BigInt.asUintN(64, pc + immB(insn));
        if ((target & 1n) !== 0n) return null;
        return { op: name, rs1, rs2, target };
      }
      case 0x03: {
        const spec = [
          ["LD", 1, true], ["LD", 2, true], ["LD", 4, true], ["LD", 8, false],
          ["LD", 1, false], ["LD", 2, false], ["LD", 4, false], null,
        ][f3];
        if (!spec) return null;
        return { op: "LOAD", rd, rs1, imm: immI(insn), sz: spec[1], signed: spec[2] };
      }
      case 0x23: {
        const sz = [1, 2, 4, 8][f3];
        if (!sz) return null;
        return { op: "STORE", rs1, rs2, imm: immS(insn), sz };
      }
      case 0x13: {
        const map = { 0: "ADDI", 2: "SLTI", 3: "SLTIU", 4: "XORI", 6: "ORI", 7: "ANDI" };
        if (map[f3]) return { op: map[f3], rd, rs1, imm: immI(insn) };
        const sh = BigInt((insn >>> 20) & 0x3f);
        if (f3 === 1) return { op: "SLLI", rd, rs1, imm: sh };
        if (f3 === 5) return { op: ((insn >>> 30) & 1) ? "SRAI" : "SRLI", rd, rs1, imm: sh };
        return null;
      }
      case 0x1b: {
        const sh = BigInt((insn >>> 20) & 0x1f);
        if (f3 === 0) return { op: "ADDIW", rd, rs1, imm: immI(insn) };
        if (f3 === 1) return { op: "SLLIW", rd, rs1, imm: sh };
        if (f3 === 5) return { op: ((insn >>> 30) & 1) ? "SRAIW" : "SRLIW", rd, rs1, imm: sh };
        return null;
      }
      case 0x33:
        if (f7 === 0) {
          const ops = ["ADD", "SLL", "SLT", "SLTU", "XOR", "SRL", "OR", "AND"];
          return { op: ops[f3], rd, rs1, rs2 };
        }
        if (f7 === 0x20) {
          if (f3 === 0) return { op: "SUB", rd, rs1, rs2 };
          if (f3 === 5) return { op: "SRA", rd, rs1, rs2 };
          return null;
        }
        if (f7 === 1 && f3 === 0) return { op: "MUL", rd, rs1, rs2 };
        return null;
      case 0x3b:
        if (f7 === 0) {
          const ops = { 0: "ADDW", 1: "SLLW", 5: "SRLW" };
          return ops[f3] ? { op: ops[f3], rd, rs1, rs2 } : null;
        }
        if (f7 === 0x20) {
          if (f3 === 0) return { op: "SUBW", rd, rs1, rs2 };
          if (f3 === 5) return { op: "SRAW", rd, rs1, rs2 };
          return null;
        }
        if (f7 === 1 && f3 === 0) return { op: "MULW", rd, rs1, rs2 };
        return null;
      case 0x0f:
        if (f3 === 0) return { op: "NOP" };
        return null;
      default:
        return null;
    }
  }

  function createJit(wasmExports) {
    if (!wasmExports || !wasmExports.emu_jit_abi_ptr) return null;
    const abiPtr = wasmExports.emu_jit_abi_ptr();
    const u32 = new Uint32Array(wasmExports.memory.buffer, abiPtr, 32);
    const abi = {
      cpuPtr: u32[0],
      offRegs: u32[1],
      offPc: u32[2],
      offPriv: u32[3],
      offInstret: u32[4],
      offCycle: u32[5],
      offMip: u32[6],
      offMie: u32[7],
      offResValid: u32[8],
      offTlbGen: u32[9],
      offIcacheGen: u32[10],
      offUIcacheGen: u32[11],
      offITlbPerm: u32[12],
      offDTlbPerm: u32[13],
      offITlb: u32[14],
      offRTlb: u32[15],
      offWTlb: u32[16],
      szTlbEnt: u32[17],
      offEntVpn: u32[18],
      offEntPaddr: u32[19],
      offEntHostPtr: u32[20],
      offEntGen: u32[21],
      offEntPerm: u32[22],
      tlbMask: u32[23],
      offHotPc: u32[24],
      offStatus: u32[25],
      offJitKGen: u32[26],
      offFlushVaddrSeq: u32[27],
      offLastFlushVpn: u32[28],
      offJitTabPc: u32[29],
      offJitTabState: u32[30],
      jitTabMask: u32[31],
    };

    const blocks = new Map();
    const blacklist = new Map(); // pcBig -> { priv, gen }
    let disabled = false;
    let lastKGen = 0;
    let lastUGen = 0;
    let lastFlushVaddrSeq = 0;
    let cachedBuf = null;
    let cachedDv = null;
    let cachedU8 = null;
    let stats = {
      compiled: 0,
      rejected: 0,
      demoted: 0,
      revalidated: 0,
      runs: 0,
      exitsOk: 0,
      exitsMiss: 0,
      exitsBudget: 0,
      instantReentries: 0,
      sideExitBlocks: 0,
      kGenFlushes: 0,
    };

    function viewDV() {
      const buf = wasmExports.memory.buffer;
      if (buf !== cachedBuf) {
        cachedBuf = buf;
        cachedDv = new DataView(buf);
        cachedU8 = new Uint8Array(buf);
      }
      return cachedDv;
    }
    function viewU8() {
      if (wasmExports.memory.buffer !== cachedBuf) viewDV();
      return cachedU8;
    }
    function curPriv() { return viewDV().getUint32(abi.cpuPtr + abi.offPriv, true); }
    function curIgen(priv) {
      const dv = viewDV();
      return dv.getUint32(abi.cpuPtr + (priv === 0 ? abi.offUIcacheGen : abi.offJitKGen), true);
    }
    function readCpuPc() {
      return viewDV().getBigUint64(abi.cpuPtr + abi.offPc, true);
    }
    function readHotPc() {
      return viewDV().getBigUint64(abi.cpuPtr + abi.offHotPc, true);
    }

    function setJitTab(pcBig, state) {
      const h = Number((pcBig >> 1n) & BigInt(abi.jitTabMask));
      const dv = viewDV();
      dv.setBigUint64(abi.cpuPtr + abi.offJitTabPc + h * 8, pcBig, true);
      dv.setUint8(abi.cpuPtr + abi.offJitTabState + h, state);
    }

    function clearJitTabIfMatch(pcBig) {
      const h = Number((pcBig >> 1n) & BigInt(abi.jitTabMask));
      const dv = viewDV();
      if (dv.getBigUint64(abi.cpuPtr + abi.offJitTabPc + h * 8, true) === pcBig) {
        dv.setUint8(abi.cpuPtr + abi.offJitTabState + h, 0);
      }
    }

    function clearAllJitTab() {
      const u8 = viewU8();
      u8.fill(0, abi.cpuPtr + abi.offJitTabState, abi.cpuPtr + abi.offJitTabState + abi.jitTabMask + 1);
    }

    function fetchHostPtrAndPaddr(pcBig) {
      const dv = viewDV();
      const iPerm = dv.getUint32(abi.cpuPtr + abi.offITlbPerm, true);
      if (iPerm === 0) return null;
      const tGen = dv.getUint32(abi.cpuPtr + abi.offTlbGen, true);
      const vpn = pcBig >> 12n;
      const idx = Number(vpn & BigInt(abi.tlbMask));
      const ent = abi.cpuPtr + abi.offITlb + idx * abi.szTlbEnt;
      if (dv.getUint32(ent + abi.offEntGen, true) !== tGen) return null;
      if (dv.getBigUint64(ent + abi.offEntVpn, true) !== vpn) return null;
      if ((dv.getUint32(ent + abi.offEntPerm, true) & iPerm) === 0) return null;
      return {
        hostPtr: dv.getUint32(ent + abi.offEntHostPtr, true),
        paddr: dv.getBigUint64(ent + abi.offEntPaddr, true),
      };
    }

    function syncInvalidations() {
      const dv = viewDV();
      const seq = dv.getUint32(abi.cpuPtr + abi.offFlushVaddrSeq, true);
      if (seq !== lastFlushVaddrSeq) {
        const delta = (seq - lastFlushVaddrSeq) >>> 0;
        lastFlushVaddrSeq = seq;
        if (delta === 1) {
          const vpn = dv.getBigUint64(abi.cpuPtr + abi.offLastFlushVpn, true);
          for (const [k, b] of blocks) {
            if (b.vpns.has(vpn)) {
              clearJitTabIfMatch(k);
              blocks.delete(k);
            }
          }
          for (const [k] of blacklist) {
            if ((k >> 12n) === vpn) {
              clearJitTabIfMatch(k);
              blacklist.delete(k);
            }
          }
        } else {
          // FENCE.I (seq += 2) or multi-flush: keep compiled Wasm modules and S-mode blacklist,
          // mark every block for byte-exact rawBytes + paddr verification before next run!
          let marked = false;
          for (const [, b] of blocks) {
            b.needReval = true;
            marked = true;
          }
          // Only drop U-mode blacklist entries (S-mode kernel .text loops stay filtered)
          for (const [k, info] of blacklist) {
            if (info.priv === 0) {
              clearJitTabIfMatch(k);
              blacklist.delete(k);
            }
          }
          if (marked) stats.kGenFlushes++;
        }
      }

      const kGen = dv.getUint32(abi.cpuPtr + abi.offJitKGen, true);
      if (kGen !== lastKGen) {
        if (lastKGen !== 0) {
          // On kernel SFENCE.VMA/kGen bump, mark S-mode blocks for lazy paddr revalidation
          // instead of discarding & recompiling unchanged linear .text loops!
          let marked = false;
          for (const [, b] of blocks) {
            if (b.priv !== 0) {
              b.needReval = true;
              marked = true;
            }
          }
          if (marked) stats.kGenFlushes++;
        }
        lastKGen = kGen;
      }

      const uGen = dv.getUint32(abi.cpuPtr + abi.offUIcacheGen, true);
      if (uGen !== lastUGen) {
        if (lastUGen !== 0) {
          for (const [k, b] of blocks) {
            if (b.priv === 0) {
              clearJitTabIfMatch(k);
              blocks.delete(k);
            }
          }
          for (const [k, info] of blacklist) {
            if (info.priv === 0) {
              clearJitTabIfMatch(k);
              blacklist.delete(k);
            }
          }
        }
        lastUGen = uGen;
      }
    }

    function fetchHostPtr(pcBig) {
      const dv = viewDV();
      const iPerm = dv.getUint32(abi.cpuPtr + abi.offITlbPerm, true);
      if (iPerm === 0) return 0;
      const tGen = dv.getUint32(abi.cpuPtr + abi.offTlbGen, true);
      const vpn = pcBig >> 12n;
      const idx = Number(vpn & BigInt(abi.tlbMask));
      const ent = abi.cpuPtr + abi.offITlb + idx * abi.szTlbEnt;
      if (dv.getUint32(ent + abi.offEntGen, true) !== tGen) return 0;
      if (dv.getBigUint64(ent + abi.offEntVpn, true) !== vpn) return 0;
      if ((dv.getUint32(ent + abi.offEntPerm, true) & iPerm) === 0) return 0;
      return dv.getUint32(ent + abi.offEntHostPtr, true);
    }

    function compileBlock(entryPc) {
      if (disabled) return null;
      syncInvalidations();
      if ((entryPc & 1n) !== 0n) return null;

      const priv = curPriv();
      const igen = curIgen(priv);
      const bl = blacklist.get(entryPc);
      if (bl) {
        if (bl.priv === priv && bl.gen === igen) {
          setJitTab(entryPc, 2);
          return null;
        }
        blacklist.delete(entryPc);
      }

      const dv = viewDV();
      const insns = [];
      let pc = entryPc;
      let hasSelfLoop = false;
      let hasStore = false;
      let hasMem = false;
      let sideExits = 0;
      const vpns = new Map(); // vpn -> paddr
      const rawSlices = []; // [{ pc, len, bytes }] for byte-exact FENCE.I coherence

      for (let i = 0; i < MAX_BLOCK_INSNS; i++) {
        const off = Number(pc & 0xfffn);
        if (off > 4092) break; // stop before page boundary
        const t = fetchHostPtrAndPaddr(pc);
        if (!t || t.hostPtr === 0) break;
        const hostPage = t.hostPtr;
        vpns.set(pc >> 12n, t.paddr);

        const lo = dv.getUint16(hostPage + off, true);
        let rawInsn = 0;
        let len = 0;
        let hi = 0;
        if ((lo & 3) !== 3) {
          rawInsn = decompress16(lo);
          if (rawInsn === 0) break;
          len = 2;
        } else {
          hi = dv.getUint16(hostPage + off + 2, true);
          rawInsn = (lo | (hi << 16)) >>> 0;
          len = 4;
        }

        const dec = decodeInsn(rawInsn, pc);
        if (!dec) break;

        rawSlices.push(len === 2 ? lo : rawInsn);
        dec.pc = pc;
        dec.len = len;
        dec.nextPc = BigInt.asUintN(64, pc + BigInt(len));
        insns.push(dec);

        if (dec.op === "LOAD") hasMem = true;
        if (dec.op === "STORE") { hasMem = true; hasStore = true; }

        if (dec.op === "JAL") {
          if (dec.target === entryPc) hasSelfLoop = true;
          break;
        }
        if (dec.op === "JALR") break;
        if (dec.op === "BEQ" || dec.op === "BNE" || dec.op === "BLT" ||
            dec.op === "BGE" || dec.op === "BLTU" || dec.op === "BGEU") {
          if (dec.target === entryPc) {
            hasSelfLoop = true;
            break;
          }
          // Phase 3B Trace + Side-Exits: allow up to MAX_SIDE_EXITS branches exiting to C
          if (sideExits < MAX_SIDE_EXITS) {
            dec.isSideExit = true;
            sideExits++;
            pc = dec.nextPc;
            continue;
          }
          break;
        }

        pc = dec.nextPc;
      }

      if (insns.length < MIN_BLOCK_INSNS || !hasSelfLoop) {
        if (blacklist.size >= MAX_BLACKLIST) {
          blacklist.clear();
          clearAllJitTab();
          for (const [k, b] of blocks) {
            if (b.priv === priv && b.gen === igen) setJitTab(k, 1);
          }
        }
        blacklist.set(entryPc, { priv, gen: igen });
        setJitTab(entryPc, 2);
        stats.rejected++;
        return null;
      }

      // Collect used & dirty guest registers (1..31)
      let usedMask = 0;
      let dirtyMask = 0;
      for (const d of insns) {
        if (d.rs1) usedMask |= (1 << d.rs1);
        if (d.rs2) usedMask |= (1 << d.rs2);
        if (d.rd) {
          usedMask |= (1 << d.rd);
          dirtyMask |= (1 << d.rd);
        }
      }

      // Local layout:
      //   0: $budget (i32 param)
      //   1: $step (i32)
      //   2: $exitCode (i32)  0=ok, 1=miss/irq/res, 2=budget
      //   3: $exitPc (i64)
      //   4: $addr (i64)
      //   5: $ent (i32)
      //   6: $tlbGen (i32)
      //   7: $dPerm (i32)
      //   8: $irqCnt (i32)
      //   9..: guest regs (i64)
      const L_BUDGET = 0;
      const L_STEP = 1;
      const L_EXIT_CODE = 2;
      const L_EXIT_PC = 3;
      const L_ADDR = 4;
      const L_ENT = 5;
      const L_TLB_GEN = 6;
      const L_D_PERM = 7;
      const L_IRQ_CNT = 8;

      const regLocal = new Int32Array(32).fill(-1);
      let nextLocal = 9;
      for (let r = 1; r < 32; r++) {
        if (usedMask & (1 << r)) regLocal[r] = nextLocal++;
      }
      const numGuestLocals = nextLocal - 9;

      const code = [];
      const cpu = abi.cpuPtr;

      function emitLoadReg(r) {
        if (r === 0) emitI64Const(code, 0n);
        else emitLocalGet(code, regLocal[r]);
      }

      function emitStoreReg(r, emitVal) {
        if (r === 0) return;
        emitVal();
        emitLocalSet(code, regLocal[r]);
      }

      function emitExit(exitCode, exitPcBig, stepInc, extraDepth) {
        if (stepInc > 0) {
          emitLocalGet(code, L_STEP);
          emitI32Const(code, stepInc);
          code.push(W.I32_ADD);
          emitLocalSet(code, L_STEP);
        }
        emitI64Const(code, exitPcBig);
        emitLocalSet(code, L_EXIT_PC);
        emitI32Const(code, exitCode);
        emitLocalSet(code, L_EXIT_CODE);
        code.push(W.BR); uleb(code, (hasSelfLoop ? 1 : 0) + (extraDepth || 0));
      }

      function emitExitDynamicPc(exitCode, stepInc, extraDepth) {
        // expects target i64 already on stack!
        emitLocalSet(code, L_EXIT_PC);
        if (stepInc > 0) {
          emitLocalGet(code, L_STEP);
          emitI32Const(code, stepInc);
          code.push(W.I32_ADD);
          emitLocalSet(code, L_STEP);
        }
        emitI32Const(code, exitCode);
        emitLocalSet(code, L_EXIT_CODE);
        code.push(W.BR); uleb(code, (hasSelfLoop ? 1 : 0) + (extraDepth || 0));
      }

      // If block has stores and reservation_valid != 0, bail immediately before touching guest state
      if (hasStore) {
        emitI32Const(code, cpu);
        emitMemOp(code, W.I32_LOAD8_U, 0, abi.offResValid);
        code.push(W.IF, W.VOID);
        emitI32Const(code, 1);
        code.push(W.RET);
        code.push(W.END);
      }

      // Load invariant TLB state if block accesses memory
      if (hasMem) {
        emitI32Const(code, cpu);
        emitMemOp(code, W.I32_LOAD, 2, abi.offTlbGen);
        emitLocalSet(code, L_TLB_GEN);
        emitI32Const(code, cpu);
        emitMemOp(code, W.I32_LOAD, 2, abi.offDTlbPerm);
        emitLocalSet(code, L_D_PERM);
      }

      // Prologue: load used guest regs into Wasm i64 locals
      for (let r = 1; r < 32; r++) {
        if (regLocal[r] >= 0) {
          emitI32Const(code, cpu);
          emitMemOp(code, W.I64_LOAD, 3, abi.offRegs + r * 8);
          emitLocalSet(code, regLocal[r]);
        }
      }

      // Outer exit block (depth 0 inside block, depth 1 inside loop)
      code.push(W.BLOCK, W.VOID);
      if (hasSelfLoop) code.push(W.LOOP, W.VOID);

      function emitTlbCheckOrBail(tlbOff, sz, insnPc, stepBefore) {
        // Compute addr = regs[rs1] + imm already in L_ADDR
        const maxOff = 4096 - sz;
        if (sz > 1) {
          emitLocalGet(code, L_ADDR);
          code.push(W.I32_WRAP_I64);
          emitI32Const(code, 0xfff);
          code.push(W.I32_AND);
          emitI32Const(code, maxOff);
          code.push(W.I32_GT_U);
          code.push(W.IF, W.VOID);
          emitExit(1, insnPc, stepBefore, 1);
          code.push(W.END);
        }

        // ent = cpu + tlbOff + ((i32(addr >> 12) & tlbMask) * szTlbEnt)
        emitLocalGet(code, L_ADDR);
        emitI64Const(code, 12n);
        code.push(W.I64_SHR_U);
        code.push(W.I32_WRAP_I64);
        emitI32Const(code, abi.tlbMask);
        code.push(W.I32_AND);
        emitI32Const(code, abi.szTlbEnt);
        code.push(W.I32_MUL);
        emitI32Const(code, cpu + tlbOff);
        code.push(W.I32_ADD);
        emitLocalTee(code, L_ENT);

        // Check vpn match
        emitMemOp(code, W.I64_LOAD, 3, abi.offEntVpn);
        emitLocalGet(code, L_ADDR);
        emitI64Const(code, 12n);
        code.push(W.I64_SHR_U);
        code.push(W.I64_NE);
        code.push(W.IF, W.VOID);
        emitExit(1, insnPc, stepBefore, 1);
        code.push(W.END);

        // Check gen match
        emitLocalGet(code, L_ENT);
        emitMemOp(code, W.I32_LOAD, 2, abi.offEntGen);
        emitLocalGet(code, L_TLB_GEN);
        code.push(W.I32_NE);
        code.push(W.IF, W.VOID);
        emitExit(1, insnPc, stepBefore, 1);
        code.push(W.END);

        // Check perm bit
        emitLocalGet(code, L_ENT);
        emitMemOp(code, W.I32_LOAD, 2, abi.offEntPerm);
        emitLocalGet(code, L_D_PERM);
        code.push(W.I32_AND);
        code.push(W.I32_EQZ);
        code.push(W.IF, W.VOID);
        emitExit(1, insnPc, stepBefore, 1);
        code.push(W.END);

        // Leave host_ptr + (addr & 0xFFF) on stack
        emitLocalGet(code, L_ENT);
        emitMemOp(code, W.I32_LOAD, 2, abi.offEntHostPtr);
        emitLocalGet(code, L_ADDR);
        code.push(W.I32_WRAP_I64);
        emitI32Const(code, 0xfff);
        code.push(W.I32_AND);
        code.push(W.I32_ADD);
      }

      function emitBackEdge(stepAfter, extraDepth) {
        const d = extraDepth || 0;
        emitLocalGet(code, L_STEP);
        emitI32Const(code, stepAfter);
        code.push(W.I32_ADD);
        emitLocalTee(code, L_STEP);
        emitLocalGet(code, L_BUDGET);
        code.push(W.I32_GE_U);
        code.push(W.IF, W.VOID);
        emitI64Const(code, entryPc);
        emitLocalSet(code, L_EXIT_PC);
        emitI32Const(code, 2);
        emitLocalSet(code, L_EXIT_CODE);
        code.push(W.BR); uleb(code, 2 + d); // break outer exit block (inside budget if + loop)
        code.push(W.END);

        // Poll interrupts every 256 back-edges
        emitLocalGet(code, L_IRQ_CNT);
        emitI32Const(code, 1);
        code.push(W.I32_ADD);
        emitLocalTee(code, L_IRQ_CNT);
        emitI32Const(code, 255);
        code.push(W.I32_AND);
        code.push(W.I32_EQZ);
        code.push(W.IF, W.VOID);
        emitI32Const(code, cpu);
        emitMemOp(code, W.I64_LOAD, 3, abi.offMip);
        emitI32Const(code, cpu);
        emitMemOp(code, W.I64_LOAD, 3, abi.offMie);
        code.push(W.I64_AND);
        emitI64Const(code, 0n);
        code.push(W.I64_NE);
        code.push(W.IF, W.VOID);
        emitI64Const(code, entryPc);
        emitLocalSet(code, L_EXIT_PC);
        emitI32Const(code, 1);
        emitLocalSet(code, L_EXIT_CODE);
        code.push(W.BR); uleb(code, 3 + d); // break outer exit block (inside irq-ne if + 256 if + loop)
        code.push(W.END);
        code.push(W.END);

        code.push(W.BR); uleb(code, d); // continue loop
      }

      function emitBin64(d, opByte) {
        emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitLoadReg(d.rs2); code.push(opByte); });
      }
      function emitBinImm64(d, opByte) {
        emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitI64Const(code, d.imm); code.push(opByte); });
      }
      function emitBinW(d, opByte) {
        emitStoreReg(d.rd, () => {
          emitLoadReg(d.rs1); code.push(W.I32_WRAP_I64);
          emitLoadReg(d.rs2); code.push(W.I32_WRAP_I64);
          code.push(opByte, W.I64_EXTEND_I32_S);
        });
      }
      function emitBinImmW(d, opByte) {
        emitStoreReg(d.rd, () => {
          emitLoadReg(d.rs1); code.push(W.I32_WRAP_I64);
          emitI32Const(code, Number(d.imm & 0xffffffffn));
          code.push(opByte, W.I64_EXTEND_I32_S);
        });
      }

      let exited = false;
      for (let i = 0; i < insns.length; i++) {
        const d = insns[i];
        switch (d.op) {
          case "NOP": break;
          case "LUI":   emitStoreReg(d.rd, () => emitI64Const(code, d.imm)); break;
          case "AUIPC": emitStoreReg(d.rd, () => emitI64Const(code, d.imm)); break;
          case "ADDI":  emitBinImm64(d, W.I64_ADD); break;
          case "XORI":  emitBinImm64(d, W.I64_XOR); break;
          case "ORI":   emitBinImm64(d, W.I64_OR); break;
          case "ANDI":  emitBinImm64(d, W.I64_AND); break;
          case "SLLI":  emitBinImm64(d, W.I64_SHL); break;
          case "SRLI":  emitBinImm64(d, W.I64_SHR_U); break;
          case "SRAI":  emitBinImm64(d, W.I64_SHR_S); break;
          case "SLTI":  emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitI64Const(code, d.imm); code.push(W.I64_LT_S, W.I64_EXTEND_I32_U); }); break;
          case "SLTIU": emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitI64Const(code, d.imm); code.push(W.I64_LT_U, W.I64_EXTEND_I32_U); }); break;
          case "ADDIW": emitBinImmW(d, W.I32_ADD); break;
          case "SLLIW": emitBinImmW(d, W.I32_SHL); break;
          case "SRLIW": emitBinImmW(d, W.I32_SHR_U); break;
          case "SRAIW": emitBinImmW(d, W.I32_SHR_S); break;
          case "ADD":   emitBin64(d, W.I64_ADD); break;
          case "SUB":   emitBin64(d, W.I64_SUB); break;
          case "SLL":   emitBin64(d, W.I64_SHL); break;
          case "SRL":   emitBin64(d, W.I64_SHR_U); break;
          case "SRA":   emitBin64(d, W.I64_SHR_S); break;
          case "XOR":   emitBin64(d, W.I64_XOR); break;
          case "OR":    emitBin64(d, W.I64_OR); break;
          case "AND":   emitBin64(d, W.I64_AND); break;
          case "MUL":   emitBin64(d, W.I64_MUL); break;
          case "SLT":   emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitLoadReg(d.rs2); code.push(W.I64_LT_S, W.I64_EXTEND_I32_U); }); break;
          case "SLTU":  emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitLoadReg(d.rs2); code.push(W.I64_LT_U, W.I64_EXTEND_I32_U); }); break;
          case "ADDW":  emitBinW(d, W.I32_ADD); break;
          case "SUBW":  emitBinW(d, W.I32_SUB); break;
          case "SLLW":  emitBinW(d, W.I32_SHL); break;
          case "SRLW":  emitBinW(d, W.I32_SHR_U); break;
          case "SRAW":  emitBinW(d, W.I32_SHR_S); break;
          case "MULW":  emitBinW(d, W.I32_MUL); break;
          case "LOAD": {
            emitLoadReg(d.rs1);
            emitI64Const(code, d.imm);
            code.push(W.I64_ADD);
            emitLocalSet(code, L_ADDR);
            emitTlbCheckOrBail(abi.offRTlb, d.sz, d.pc, i);
            const loadOp =
              d.sz === 8 ? W.I64_LOAD :
              d.sz === 4 ? (d.signed ? W.I64_LOAD32_S : W.I64_LOAD32_U) :
              d.sz === 2 ? (d.signed ? W.I64_LOAD16_S : W.I64_LOAD16_U) :
                           (d.signed ? W.I64_LOAD8_S : W.I64_LOAD8_U);
            if (d.rd !== 0) {
              emitMemOp(code, loadOp, 0, 0);
              emitLocalSet(code, regLocal[d.rd]);
            } else {
              emitMemOp(code, loadOp, 0, 0);
              code.push(0x1a); // drop
            }
            break;
          }
          case "STORE": {
            emitLoadReg(d.rs1);
            emitI64Const(code, d.imm);
            code.push(W.I64_ADD);
            emitLocalSet(code, L_ADDR);
            emitTlbCheckOrBail(abi.offWTlb, d.sz, d.pc, i);
            emitLoadReg(d.rs2);
            const storeOp =
              d.sz === 8 ? W.I64_STORE :
              d.sz === 4 ? W.I64_STORE32 :
              d.sz === 2 ? W.I64_STORE16 : W.I64_STORE8;
            emitMemOp(code, storeOp, 0, 0);
            break;
          }
          case "JAL":
            if (d.rd) emitStoreReg(d.rd, () => emitI64Const(code, d.nextPc));
            if (d.target === entryPc && hasSelfLoop) {
              emitBackEdge(i + 1, 0);
            } else {
              emitExit(0, d.target, i + 1, 0);
            }
            exited = true;
            break;
          case "JALR":
            // Compute target BEFORE overwriting rd (handles rs1 == rd)
            emitLoadReg(d.rs1);
            emitI64Const(code, d.imm);
            code.push(W.I64_ADD);
            emitI64Const(code, ~1n);
            code.push(W.I64_AND);
            if (d.rd) emitStoreReg(d.rd, () => emitI64Const(code, d.nextPc));
            emitExitDynamicPc(0, i + 1, 0);
            exited = true;
            break;
          case "BEQ": case "BNE": case "BLT": case "BGE": case "BLTU": case "BGEU": {
            const cmp = { BEQ: W.I64_EQ, BNE: W.I64_NE, BLT: W.I64_LT_S, BGE: W.I64_GE_S, BLTU: W.I64_LT_U, BGEU: W.I64_GE_U }[d.op];
            emitLoadReg(d.rs1);
            emitLoadReg(d.rs2);
            code.push(cmp);
            code.push(W.IF, W.VOID);
            if (d.target === entryPc && hasSelfLoop) {
              emitBackEdge(i + 1, 1);
            } else {
              emitExit(0, d.target, i + 1, 1);
            }
            code.push(W.END);
            if (d.isSideExit) {
              break; // fall-through continues inside the trace loop!
            }
            emitExit(0, d.nextPc, i + 1, 0);
            exited = true;
            break;
          }
        }
      }

      if (!exited) {
        const last = insns[insns.length - 1];
        emitExit(0, last.nextPc, insns.length);
      }

      if (hasSelfLoop) code.push(W.END); // end loop
      code.push(W.END); // end outer block

      // Epilogue: store dirty guest regs back to cpu->regs[]
      for (let r = 1; r < 32; r++) {
        if ((dirtyMask & (1 << r)) && regLocal[r] >= 0) {
          emitI32Const(code, cpu);
          emitLocalGet(code, regLocal[r]);
          emitMemOp(code, W.I64_STORE, 3, abi.offRegs + r * 8);
        }
      }
      // Write cpu->pc = $exitPc
      emitI32Const(code, cpu);
      emitLocalGet(code, L_EXIT_PC);
      emitMemOp(code, W.I64_STORE, 3, abi.offPc);
      // Write cpu->instret += $step; cpu->cycle = cpu->instret
      emitI32Const(code, cpu);
      emitI32Const(code, cpu);
      emitMemOp(code, W.I64_LOAD, 3, abi.offInstret);
      emitLocalGet(code, L_STEP);
      code.push(W.I64_EXTEND_I32_U, W.I64_ADD);
      emitLocalTee(code, L_ADDR); // reuse L_ADDR as scratch
      emitMemOp(code, W.I64_STORE, 3, abi.offInstret);
      emitI32Const(code, cpu);
      emitLocalGet(code, L_ADDR);
      emitMemOp(code, W.I64_STORE, 3, abi.offCycle);
      // Return $exitCode
      emitLocalGet(code, L_EXIT_CODE);
      code.push(W.END); // end func

      // Assemble Wasm module
      const localsDecl = [
        [2, W.I32], // $step, $exitCode
        [2, W.I64], // $exitPc, $addr
        [4, W.I32], // $ent, $tlbGen, $dPerm, $irqCnt
      ];
      if (numGuestLocals > 0) localsDecl.push([numGuestLocals, W.I64]);

      const funcBody = [];
      uleb(funcBody, localsDecl.length);
      for (const [cnt, type] of localsDecl) { uleb(funcBody, cnt); funcBody.push(type); }
      for (let i = 0; i < code.length; i++) funcBody.push(code[i]);

      const typeBody = [1, 0x60, 1, W.I32, 1, W.I32]; // (i32) -> i32
      const importBody = [1, ...strBytes("env"), ...strBytes("memory"), 0x02, 0x00, 0x01]; // min=1 page
      const funcSecBody = [1, 0];
      const exportBody = [1, ...strBytes("run"), 0x00, 0];
      const codeBody = [1];
      uleb(codeBody, funcBody.length);
      for (let i = 0; i < funcBody.length; i++) codeBody.push(funcBody[i]);

      const bytes = new Uint8Array([
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        ...section(0x01, typeBody),
        ...section(0x02, importBody),
        ...section(0x03, funcSecBody),
        ...section(0x07, exportBody),
        ...section(0x0a, codeBody),
      ]);

      const rawSig = insns.map((d, idx) => ({ pc: d.pc, len: d.len, word: rawSlices[idx] }));
      try {
        const mod = new WebAssembly.Module(bytes);
        const inst = new WebAssembly.Instance(mod, { env: { memory: wasmExports.memory } });
        const entry = {
          fn: inst.exports.run,
          priv,
          gen: igen,
          pc: entryPc,
          len: insns.length,
          selfLoop: hasSelfLoop,
          sideExits,
          vpns,
          rawSig,
          needReval: false,
          runs: 0,
          insns: 0,
        };
        if (blocks.size >= MAX_BLOCKS) {
          // Prune stale generation entries before evicting oldest active block
          for (const [k, v] of blocks) {
            if (v.priv !== priv || v.gen !== igen) {
              clearJitTabIfMatch(k);
              blocks.delete(k);
            }
          }
          if (blocks.size >= MAX_BLOCKS) {
            const oldest = blocks.keys().next().value;
            clearJitTabIfMatch(oldest);
            blocks.delete(oldest);
          }
        }
        blocks.set(entryPc, entry);
        setJitTab(entryPc, 1);
        stats.compiled++;
        if (sideExits > 0) stats.sideExitBlocks++;
        return entry;
      } catch (e) {
        if (e instanceof EvalError || (e && e.name === "CompileError")) {
          disabled = true;
        }
        blacklist.set(entryPc, { priv, gen: igen });
        setJitTab(entryPc, 2);
        stats.rejected++;
        return null;
      }
    }

    function lookupBlock(pc) {
      syncInvalidations();
      const b = blocks.get(pc);
      if (!b) return null;
      const priv = curPriv();
      const igen = curIgen(priv);
      if (b.priv !== priv) {
        clearJitTabIfMatch(pc);
        blocks.delete(pc);
        blacklist.delete(pc);
        return null;
      }
      if (b.priv === 0 && b.gen !== igen) {
        clearJitTabIfMatch(pc);
        blocks.delete(pc);
        blacklist.delete(pc);
        return null;
      }
      if (b.needReval) {
        // Revalidate every page's physical address AND every instruction word (FENCE.I safe).
        // If i_tlb entry was just flushed and isn't refilled yet, fall back to C without deleting.
        const pagePtrs = new Map();
        for (const [vpn, expectedPaddr] of b.vpns) {
          const t = fetchHostPtrAndPaddr(vpn << 12n);
          if (!t) return null;
          if (t.paddr !== expectedPaddr) {
            clearJitTabIfMatch(pc);
            blocks.delete(pc);
            return null;
          }
          pagePtrs.set(vpn, t.hostPtr);
        }
        const dv = viewDV();
        for (let i = 0; i < b.rawSig.length; i++) {
          const s = b.rawSig[i];
          const hp = pagePtrs.get(s.pc >> 12n);
          const off = Number(s.pc & 0xfffn);
          const cur = s.len === 2 ? dv.getUint16(hp + off, true) : dv.getUint32(hp + off, true);
          if (cur !== s.word) {
            clearJitTabIfMatch(pc);
            blocks.delete(pc);
            return null;
          }
        }
        b.needReval = false;
        b.gen = igen;
        stats.revalidated++;
      }
      return b;
    }

    function runChain(budget) {
      syncInvalidations();
      let rem = budget | 0;
      let chained = 0;
      while (rem > 0 && chained < 32) {
        const pc = readCpuPc();
        const b = lookupBlock(pc);
        if (!b) return 1; // miss -> let C run
        const dv = viewDV();
        const before = dv.getBigUint64(abi.cpuPtr + abi.offInstret, true);
        const rc = b.fn(rem);
        const after = viewDV().getBigUint64(abi.cpuPtr + abi.offInstret, true);
        const executed = Number(after - before);
        stats.runs++;
        b.runs++;
        b.insns += executed;
        rem -= executed;
        // Adaptive profitability gate: demote ultra-short loops (< 96 insns/call after 16 calls)
        if (b.runs === PROFIT_CHECK_RUNS && b.insns < PROFIT_CHECK_RUNS * MIN_AVG_INSNS) {
          blocks.delete(b.pc);
          blacklist.set(b.pc, { priv: b.priv, gen: b.gen });
          setJitTab(b.pc, 2);
          stats.demoted++;
        }
        if (rc === 0) {
          stats.exitsOk++;
          chained++;
          continue; // try chaining to next compiled block!
        }
        if (rc === 2) {
          stats.exitsBudget++;
          return 2; // budget exhausted
        }
        stats.exitsMiss++;
        return 1; // TLB miss / IRQ / reservation -> C fallback
      }
      return rem <= 0 ? 2 : 0;
    }

    function handleJitReq(budget) {
      const hotPc = readHotPc();
      if (wasmExports.emu_jit_clear_status) wasmExports.emu_jit_clear_status();
      if (lookupBlock(hotPc)) {
        stats.instantReentries++;
      } else {
        compileBlock(hotPc);
      }
      // Run immediately if current PC is compiled
      if (lookupBlock(readCpuPc())) {
        return runChain(budget);
      }
      return 1;
    }

    function flush() {
      blocks.clear();
      blacklist.clear();
      clearAllJitTab();
      const dv = viewDV();
      lastKGen = dv.getUint32(abi.cpuPtr + abi.offJitKGen, true);
      lastUGen = dv.getUint32(abi.cpuPtr + abi.offUIcacheGen, true);
      lastFlushVaddrSeq = dv.getUint32(abi.cpuPtr + abi.offFlushVaddrSeq, true);
    }

    function getStats() {
      return { ...stats, activeBlocks: blocks.size, blacklisted: blacklist.size, disabled };
    }

    return { compileBlock, lookupBlock, runChain, handleJitReq, flush, getStats, abi, readCpuPc, readHotPc, syncInvalidations };
  }

  root.rvemuJit = { createJit };
})(typeof self !== "undefined" ? self : globalThis);
