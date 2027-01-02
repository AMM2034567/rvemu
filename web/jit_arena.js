/* Pure-JS zero-dependency RV64IM(C) -> WebAssembly Superblock / Code Arena DBT (Stage 4A).
 * Compiles batches of hot S-mode basic blocks into shared-memory Wasm Code Arenas with:
 *   - Single br_table dispatch loop & direct block-to-block chaining (~1 ns, zero JS/C bounce)
 *   - All used guest registers (x1..x31) resident in Wasm i64 locals across chained blocks
 *   - RV64I + C + MUL/MULW + exact trap-free DIV/DIVU/REM/REMU/DIVW/DIVUW/REMW/REMUW
 *   - Inline Sv39 TLB checks + reservation_valid store guard + IRQ/budget polling
 *   - FENCE.I byte-exact rawSig revalidation & SFENCE.VMA paddr revalidation
 *   - Zero SW_BACK_EDGE interpreter probe tax (C fallback runs with jit_enabled = 0) */
(function (root) {
  "use strict";

  const DEFAULT_ARENA_SIZE = 64;
  const DEFAULT_MAX_ARENAS = 24;
  const DEFAULT_HOT_THRESHOLD = 16;
  const MAX_BLOCK_INSNS = 48;
  const MAX_JAL_INLINE = 12;
  const IRQ_CHAIN_MASK = 63; // poll mip & mie every 64 chained blocks (and on backward edges)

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
    BR: 0x0c, BR_IF: 0x0d, BR_TABLE: 0x0e, RET: 0x0f,
    CALL: 0x10, CALL_INDIRECT: 0x11, DROP: 0x1a,
    LOCAL_GET: 0x20, LOCAL_SET: 0x21, LOCAL_TEE: 0x22,
    GLOBAL_GET: 0x23, GLOBAL_SET: 0x24,
    I32_LOAD: 0x28, I64_LOAD: 0x29,
    I32_LOAD8_U: 0x2d, I32_LOAD16_U: 0x2f,
    I64_LOAD8_S: 0x30, I64_LOAD8_U: 0x31,
    I64_LOAD16_S: 0x32, I64_LOAD16_U: 0x33,
    I64_LOAD32_S: 0x34, I64_LOAD32_U: 0x35,
    I32_STORE16: 0x3b, I64_STORE: 0x37,
    I64_STORE8: 0x3c, I64_STORE16: 0x3d, I64_STORE32: 0x3e,
    I32_CONST: 0x41, I64_CONST: 0x42,
    I32_EQZ: 0x45, I32_EQ: 0x46, I32_NE: 0x47, I32_LT_S: 0x48, I32_LT_U: 0x49, I32_GT_S: 0x4a, I32_GT_U: 0x4b, I32_LE_S: 0x4c, I32_LE_U: 0x4d, I32_GE_S: 0x4e, I32_GE_U: 0x4f,
    I64_EQZ: 0x50, I64_EQ: 0x51, I64_NE: 0x52, I64_LT_S: 0x53, I64_LT_U: 0x54, I64_GE_S: 0x59, I64_GE_U: 0x5a,
    I32_ADD: 0x6a, I32_SUB: 0x6b, I32_MUL: 0x6c,
    I32_DIV_S: 0x6d, I32_DIV_U: 0x6e, I32_REM_S: 0x6f, I32_REM_U: 0x70,
    I32_AND: 0x71, I32_OR: 0x72, I32_XOR: 0x73,
    I32_SHL: 0x74, I32_SHR_S: 0x75, I32_SHR_U: 0x76,
    I64_ADD: 0x7c, I64_SUB: 0x7d, I64_MUL: 0x7e,
    I64_DIV_S: 0x7f, I64_DIV_U: 0x80, I64_REM_S: 0x81, I64_REM_U: 0x82,
    I64_AND: 0x83, I64_OR: 0x84, I64_XOR: 0x85,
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

  function sext(val, bits) { return BigInt.asIntN(bits, BigInt(val)); }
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
          [1, true], [2, true], [4, true], [8, false],
          [1, false], [2, false], [4, false], null,
        ][f3];
        if (!spec) return null;
        return { op: "LOAD", rd, rs1, imm: immI(insn), sz: spec[0], signed: spec[1] };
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
        if (f7 === 1) {
          const mops = { 0: "MUL", 4: "DIV", 5: "DIVU", 6: "REM", 7: "REMU" };
          return mops[f3] ? { op: mops[f3], rd, rs1, rs2 } : null;
        }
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
        if (f7 === 1) {
          const mops = { 0: "MULW", 4: "DIVW", 5: "DIVUW", 6: "REMW", 7: "REMUW" };
          return mops[f3] ? { op: mops[f3], rd, rs1, rs2 } : null;
        }
        return null;
      case 0x0f:
        if (f3 === 0) return { op: "NOP" };
        return null;
      default:
        return null;
    }
  }

  function createArenaJit(wasmExports, opts) {
    if (!wasmExports || !wasmExports.emu_jit_abi_ptr) return null;
    const cfg = opts || {};
    const ARENA_SIZE = cfg.arenaSize || DEFAULT_ARENA_SIZE;
    const MAX_ARENAS = cfg.maxArenas || DEFAULT_MAX_ARENAS;
    const HOT_THRESHOLD = cfg.hotThreshold || DEFAULT_HOT_THRESHOLD;
    const KERNEL_ONLY = cfg.kernelOnly !== false; // Stage 4A defaults to S-mode only

    const abiPtr = wasmExports.emu_jit_abi_ptr();
    const u32 = new Uint32Array(wasmExports.memory.buffer, abiPtr, 36);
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
      offSatp: u32[32],
      htPtr: u32[33],
      missHitsPtr: u32[34],
      htMask: u32[35] || 16383,
    };

    const hasHubAbi = abi.htPtr > 0 && abi.missHitsPtr > 0 && typeof wasmExports.emu_run === "function";
    const FALLBACK_SLICE = cfg.fallbackSlice || 64;
    const BATCH_SEEDS = cfg.batchSeeds || 16;

    // Shared WebAssembly.Table for Stage 4B zero-JS-bounce call_indirect dispatch
    const arenaTable = hasHubAbi
      ? new WebAssembly.Table({ element: "anyfunc", initial: MAX_ARENAS + 2 })
      : null;
    const arenaBySlot = new Array(MAX_ARENAS + 2).fill(null);
    const freeSlots = [];
    for (let s = MAX_ARENAS; s >= 1; s--) freeSlots.push(s);
    let curEpoch = 1;
    let hubInst = null;

    const arenas = []; // array of Arena objects
    const pcToArena = new Map(); // pcBig -> { arena, idx }
    const uncompilable = new Set(); // pcBig that starts with unsupported/unaligned op
    const hotCounts = new Map(); // pcBig -> hit count
    const pendingSeeds = []; // queue of hot pcBig seeds for next arena
    const pendingSet = new Set();

    let disabled = false;
    let lastKGen = 0;
    let lastFlushVaddrSeq = 0;
    let lastExec = 0;
    let cachedBuf = null;
    let cachedDv = null;
    let cachedU16 = null;
    let cachedU32 = null;
    let epochMisses = 0;

    // Zero-BigInt direct-mapped hot dispatch table (64K entries, exact 64-bit pcLo+pcHi tag!)
    const HT_SIZE = abi.htMask + 1;
    const HT_MASK = abi.htMask;
    const htPcLo = new Uint32Array(HT_SIZE);
    const htPcHi = new Uint32Array(HT_SIZE);
    const htIdx = new Int32Array(HT_SIZE).fill(-1);
    const htArena = new Array(HT_SIZE).fill(null);

    function htHash(lo, hi) {
      return (((lo >>> 1) ^ (lo >>> 15) ^ Math.imul(hi, 2654435761)) >>> 0) & HT_MASK;
    }
    function writeMemHt(pcBig, slot, idx, epoch) {
      if (!hasHubAbi) return;
      viewDV();
      const lo = Number(pcBig & 0xffffffffn) >>> 0;
      const hi = Number((pcBig >> 32n) & 0xffffffffn) >>> 0;
      const h = htHash(lo, hi);
      const base = (abi.htPtr >>> 2) + h * 4;
      cachedU32[base] = lo;
      cachedU32[base + 1] = hi;
      cachedU32[base + 2] = (slot & 0xffff) | ((idx & 0xffff) << 16);
      cachedU32[base + 3] = epoch >>> 0;
    }
    function clearMemHtIfMatch(pcBig, slot) {
      if (!hasHubAbi) return;
      viewDV();
      const lo = Number(pcBig & 0xffffffffn) >>> 0;
      const hi = Number((pcBig >> 32n) & 0xffffffffn) >>> 0;
      const h = htHash(lo, hi);
      const base = (abi.htPtr >>> 2) + h * 4;
      if (cachedU32[base] === lo && cachedU32[base + 1] === hi && (cachedU32[base + 2] & 0xffff) === slot) {
        cachedU32[base + 2] = 0;
        cachedU32[base + 3] = 0;
      }
    }
    function stampArenaEpoch(arena, epoch) {
      if (!hasHubAbi || !arena.slot) return;
      viewDV();
      for (let i = 0; i < arena.blocks.length; i++) {
        writeMemHt(arena.blocks[i].entryPc, arena.slot, i, epoch);
      }
    }
    function htInsert(pcBig, arena, idx) {
      const lo = Number(pcBig & 0xffffffffn) >>> 0;
      const hi = Number((pcBig >> 32n) & 0xffffffffn) >>> 0;
      const h = htHash(lo, hi);
      htPcLo[h] = lo;
      htPcHi[h] = hi;
      htIdx[h] = idx;
      htArena[h] = arena;
      if (arena.slot) writeMemHt(pcBig, arena.slot, idx, curEpoch);
    }
    function htRemove(pcBig, arena) {
      const lo = Number(pcBig & 0xffffffffn) >>> 0;
      const hi = Number((pcBig >> 32n) & 0xffffffffn) >>> 0;
      const h = htHash(lo, hi);
      if (htArena[h] === arena && htPcLo[h] === lo && htPcHi[h] === hi) {
        htArena[h] = null;
        htIdx[h] = -1;
      }
      if (arena.slot) clearMemHtIfMatch(pcBig, arena.slot);
    }

    let stats = {
      arenas: 0,
      blocks: 0,
      compileMs: 0,
      totalBytes: 0,
      arenaEntries: 0,
      jitInsns: 0,
      interpInsns: 0,
      exitsOk: 0,
      exitsMiss: 0,
      exitsBudget: 0,
      revalidated: 0,
      flushes: 0,
      misses: 0,
    };

    function viewDV() {
      const buf = wasmExports.memory.buffer;
      if (buf !== cachedBuf) {
        cachedBuf = buf;
        cachedDv = new DataView(buf);
        cachedU16 = new Uint16Array(buf);
        cachedU32 = new Uint32Array(buf);
      }
      return cachedDv;
    }

    function curPriv() { return viewDV().getUint32(abi.cpuPtr + abi.offPriv, true); }
    function readCpuPc() { return viewDV().getBigUint64(abi.cpuPtr + abi.offPc, true); }
    function readInstret() { return viewDV().getBigUint64(abi.cpuPtr + abi.offInstret, true); }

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

    function isKernelPc(pcBig) {
      return !KERNEL_ONLY || curPriv() !== 0;
    }

    function dropArena(arena) {
      for (let i = 0; i < arena.blocks.length; i++) {
        const pc = arena.blocks[i].entryPc;
        const cur = pcToArena.get(pc);
        if (cur && cur.arena === arena) pcToArena.delete(pc);
        htRemove(pc, arena);
      }
      if (arena.slot) {
        arenaBySlot[arena.slot] = null;
        freeSlots.push(arena.slot);
        arena.slot = 0;
      }
      const pos = arenas.indexOf(arena);
      if (pos >= 0) arenas.splice(pos, 1);
      syncHubState();
    }

    function syncInvalidations() {
      const dv = viewDV();
      const seq = dv.getUint32(abi.cpuPtr + abi.offFlushVaddrSeq, true);
      if (seq !== lastFlushVaddrSeq) {
        const delta = (seq - lastFlushVaddrSeq) >>> 0;
        lastFlushVaddrSeq = seq;
        if (delta === 1) {
          const vpn = dv.getBigUint64(abi.cpuPtr + abi.offLastFlushVpn, true);
          for (let i = arenas.length - 1; i >= 0; i--) {
            if (arenas[i].vpns.has(vpn)) dropArena(arenas[i]);
          }
          for (const pc of uncompilable) {
            if ((pc >> 12n) === vpn) uncompilable.delete(pc);
          }
        } else {
          // FENCE.I (seq += 2) or multi-flush: lazily verify rawSig + paddr on next entry!
          for (let i = 0; i < arenas.length; i++) {
            arenas[i].needPaddrReval = true;
            arenas[i].needCodeReval = true;
          }
          uncompilable.clear();
          stats.flushes++;
        }
      }

      const kGen = dv.getUint32(abi.cpuPtr + abi.offJitKGen, true);
      if (kGen !== lastKGen) {
        if (lastKGen !== 0) {
          // SFENCE.VMA x0, x0 only requires checking page paddr (NOT all instruction words!)
          for (let i = 0; i < arenas.length; i++) arenas[i].needPaddrReval = true;
          stats.flushes++;
        }
        lastKGen = kGen;
      }
    }

    const ramPtr = typeof wasmExports.emu_ram_ptr === "function" ? wasmExports.emu_ram_ptr() : 0;
    const ramSize = typeof wasmExports.emu_ram_size === "function" ? wasmExports.emu_ram_size() : 0;
    const RAM_BASE_BIG = 0x80000000n;

    function revalidateArena(arena) {
      viewDV();
      const pagePtrs = new Map();
      for (const [vpn, expectedPaddr] of arena.vpns) {
        const t = fetchHostPtrAndPaddr(vpn << 12n);
        if (t) {
          if (t.paddr !== expectedPaddr) {
            dropArena(arena);
            return false;
          }
          pagePtrs.set(vpn, t.hostPtr);
        } else if (ramPtr && expectedPaddr >= RAM_BASE_BIG && expectedPaddr + 4096n <= RAM_BASE_BIG + BigInt(ramSize)) {
          // Page temporarily absent from i_tlb: verify rawSig directly against backing RAM!
          pagePtrs.set(vpn, ramPtr + Number(expectedPaddr - RAM_BASE_BIG));
        } else {
          return false;
        }
      }
      if (arena.needCodeReval) {
        // Fast flat typed-array verification of raw instruction words
        const flat = arena.flatSig;
        for (let i = 0; i < flat.length; i += 4) {
          const hp = pagePtrs.get(flat[i]);
          const off = flat[i + 1];
          const len = flat[i + 2];
          const expected = flat[i + 3];
          const cur = len === 2 ? cachedU16[(hp + off) >>> 1] :
            (((off & 3) === 0) ? cachedU32[(hp + off) >>> 2] :
              (cachedU16[(hp + off) >>> 1] | (cachedU16[(hp + off + 2) >>> 1] << 16)) >>> 0);
          if (cur !== expected) {
            dropArena(arena);
            return false;
          }
        }
        arena.needCodeReval = false;
      }
      arena.needPaddrReval = false;
      if (arena.slot) stampArenaEpoch(arena, curEpoch);
      stats.revalidated++;
      return true;
    }

    function decodeBasicBlock(entryPc, pageCache) {
      if ((entryPc & 1n) !== 0n) return null;
      if (KERNEL_ONLY && curPriv() === 0) return null;
      const dv = viewDV();
      const insns = [];
      const rawSig = [];
      const vpns = new Map();
      let pc = entryPc;
      let hasMem = false;
      let hasStore = false;
      let jalInlines = 0;
      const edges = [];

      for (let i = 0; i < MAX_BLOCK_INSNS; i++) {
        const off = Number(pc & 0xfffn);
        if (off > 4092) break;
        const vpn = pc >> 12n;
        let t = pageCache.get(vpn);
        if (t === undefined) {
          t = fetchHostPtrAndPaddr(pc);
          pageCache.set(vpn, t || null);
        }
        if (!t || t.hostPtr === 0) break;
        vpns.set(vpn, t.paddr);

        const hp = t.hostPtr;
        const lo = dv.getUint16(hp + off, true);
        let rawInsn = 0;
        let len = 0;
        if ((lo & 3) !== 3) {
          rawInsn = decompress16(lo);
          if (rawInsn === 0) break;
          len = 2;
        } else {
          const hi = dv.getUint16(hp + off + 2, true);
          rawInsn = (lo | (hi << 16)) >>> 0;
          len = 4;
        }

        const dec = decodeInsn(rawInsn, pc);
        if (!dec) break;

        rawSig.push({ pc, len, word: len === 2 ? lo : rawInsn });
        dec.pc = pc;
        dec.len = len;
        dec.nextPc = BigInt.asUintN(64, pc + BigInt(len));
        insns.push(dec);

        if (dec.op === "LOAD") hasMem = true;
        if (dec.op === "STORE") { hasMem = true; hasStore = true; }

        if (dec.op === "JAL") {
          // Inline short forward unconditional jumps directly (saves br_table dispatch!)
          if (dec.target > dec.pc && jalInlines < 2 && insns.length + MAX_JAL_INLINE < MAX_BLOCK_INSNS &&
              Number(dec.target & 0xfffn) <= 4092) {
            const tvpn = dec.target >> 12n;
            let tt = pageCache.get(tvpn);
            if (tt === undefined) { tt = fetchHostPtrAndPaddr(dec.target); pageCache.set(tvpn, tt || null); }
            if (tt && tt.hostPtr !== 0 && dec.rd === 0) {
              jalInlines++;
              dec.inlined = true;
              pc = dec.target;
              continue;
            }
          }
          edges.push(dec.target);
          if (dec.rd !== 0) edges.push(dec.nextPc); // also pull caller's return continuation into same arena!
          break;
        }
        if (dec.op === "JALR") break;
        if (dec.op === "BEQ" || dec.op === "BNE" || dec.op === "BLT" ||
            dec.op === "BGE" || dec.op === "BLTU" || dec.op === "BGEU") {
          edges.push(dec.nextPc, dec.target);
          break;
        }
        pc = dec.nextPc;
      }

      if (insns.length === 0) return null;
      return { entryPc, insns, rawSig, vpns, hasMem, hasStore, edges };
    }

    function compileArena(seeds) {
      if (disabled || seeds.length === 0) return null;
      if (KERNEL_ONLY && curPriv() === 0) return null;
      const t0 = performance.now();
      const priv = curPriv();
      const pageCache = new Map();

      // BFS discovery from hot seeds so loops, diamonds & adjacent blocks share 1 Arena!
      const blocks = [];
      const pcToIdx = new Map();
      const queue = [];
      const queued = new Set();

      function enqueue(pc) {
        if (queued.has(pc) || pcToArena.has(pc) || uncompilable.has(pc)) return;
        queued.add(pc);
        queue.push(pc);
      }

      for (let i = 0; i < seeds.length; i++) enqueue(seeds[i]);

      let qi = 0;
      while (qi < queue.length && blocks.length < ARENA_SIZE) {
        const pc = queue[qi++];
        if (pcToIdx.has(pc) || pcToArena.has(pc)) continue;
        const b = decodeBasicBlock(pc, pageCache);
        if (!b) {
          uncompilable.add(pc);
          continue;
        }
        pcToIdx.set(pc, blocks.length);
        blocks.push(b);
        for (let e = 0; e < b.edges.length; e++) {
          enqueue(b.edges[e]);
        }
      }

      if (blocks.length === 0) return null;

      // Aggregate arena metadata
      const vpns = new Map();
      let hasMem = false;
      let hasStore = false;
      let usedMask = 0;
      let dirtyMask = 0;
      for (let bi = 0; bi < blocks.length; bi++) {
        const b = blocks[bi];
        if (b.hasMem) hasMem = true;
        if (b.hasStore) hasStore = true;
        for (const [vpn, pa] of b.vpns) vpns.set(vpn, pa);
        for (let i = 0; i < b.insns.length; i++) {
          const d = b.insns[i];
          if (d.rs1) usedMask |= (1 << d.rs1);
          if (d.rs2) usedMask |= (1 << d.rs2);
          if (d.rd) { usedMask |= (1 << d.rd); dirtyMask |= (1 << d.rd); }
        }
      }

      // Local layout:
      //   0: $entryIdx (i32 param)
      //   1: $budget   (i32 param)
      //   2: $step     (i32)
      //   3: $exitCode (i32)  0=ok/miss-block, 1=tlb/irq/res, 2=budget
      //   4: $exitPc   (i64)
      //   5: $addr     (i64)  (reused as $tmpA)
      //   6: $tmpB     (i64)
      //   7: $ent      (i32)
      //   8: $tlbGen   (i32)
      //   9: $dPerm    (i32)
      //  10: $irqCnt   (i32)
      //  11: $wA       (i32)
      //  12: $wB       (i32)
      //  13: $retPc    (i64)  1-slot inline ra return predictor
      //  14: $retIdx   (i32)  (-1 = empty)
      //  15..: guest regs (i64)
      const L_ENTRY = 0;
      const L_BUDGET = 1;
      const L_STEP = 2;
      const L_EXIT_CODE = 3;
      const L_EXIT_PC = 4;
      const L_ADDR = 5;
      const L_TMPB = 6;
      const L_ENT = 7;
      const L_TLB_GEN = 8;
      const L_D_PERM = 9;
      const L_IRQ_CNT = 10;
      const L_WA = 11;
      const L_WB = 12;
      const L_RET_PC = 13;
      const L_RET_IDX = 14;

      const regLocal = new Int32Array(32).fill(-1);
      let nextLocal = 15;
      for (let r = 1; r < 32; r++) {
        if (usedMask & (1 << r)) regLocal[r] = nextLocal++;
      }
      const numGuestLocals = nextLocal - 15;

      const code = [];
      const cpu = abi.cpuPtr;
      const N = blocks.length;

      function emitLoadReg(r) {
        if (r === 0) emitI64Const(code, 0n);
        else emitLocalGet(code, regLocal[r]);
      }
      function emitStoreReg(r, fn) {
        if (r === 0) return;
        fn();
        emitLocalSet(code, regLocal[r]);
      }

      // Guard: if any block in arena stores and reservation_valid != 0, bail cleanly
      if (hasStore) {
        emitI32Const(code, cpu);
        emitMemOp(code, W.I32_LOAD8_U, 0, abi.offResValid);
        code.push(W.IF, W.VOID);
        emitI32Const(code, 1);
        code.push(W.RET);
        code.push(W.END);
      }

      if (hasMem) {
        emitI32Const(code, cpu);
        emitMemOp(code, W.I32_LOAD, 2, abi.offTlbGen);
        emitLocalSet(code, L_TLB_GEN);
        emitI32Const(code, cpu);
        emitMemOp(code, W.I32_LOAD, 2, abi.offDTlbPerm);
        emitLocalSet(code, L_D_PERM);
      }

      // Init 1-slot return predictor to empty (-1)
      emitI32Const(code, -1);
      emitLocalSet(code, L_RET_IDX);

      // Prologue: load used guest regs into Wasm i64 locals
      for (let r = 1; r < 32; r++) {
        if (regLocal[r] >= 0) {
          emitI32Const(code, cpu);
          emitMemOp(code, W.I64_LOAD, 3, abi.offRegs + r * 8);
          emitLocalSet(code, regLocal[r]);
        }
      }

      // Outer $exit block + $dispatch loop + N nested $b_k blocks for br_table
      code.push(W.BLOCK, W.VOID);
      code.push(W.LOOP, W.VOID);
      for (let k = 0; k <= N; k++) code.push(W.BLOCK, W.VOID); // $fall_N, $b_{N-1}, ..., $b_0

      emitLocalGet(code, L_ENTRY);
      code.push(W.BR_TABLE);
      uleb(code, N);
      for (let k = 0; k <= N; k++) uleb(code, k);

      function emitBin64(d, op) {
        emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitLoadReg(d.rs2); code.push(op); });
      }
      function emitBinImm64(d, op) {
        emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitI64Const(code, d.imm); code.push(op); });
      }
      function emitBinW(d, op) {
        emitStoreReg(d.rd, () => {
          emitLoadReg(d.rs1); code.push(W.I32_WRAP_I64);
          emitLoadReg(d.rs2); code.push(W.I32_WRAP_I64);
          code.push(op, W.I64_EXTEND_I32_S);
        });
      }
      function emitBinImmW(d, op) {
        emitStoreReg(d.rd, () => {
          emitLoadReg(d.rs1); code.push(W.I32_WRAP_I64);
          emitI32Const(code, Number(d.imm & 0xffffffffn));
          code.push(op, W.I64_EXTEND_I32_S);
        });
      }

      function emitDivRem64(d, isRem, isUnsigned) {
        if (d.rd === 0) return;
        emitLoadReg(d.rs1); emitLocalSet(code, L_ADDR);
        emitLoadReg(d.rs2); emitLocalSet(code, L_TMPB);
        emitLocalGet(code, L_TMPB);
        code.push(W.I64_EQZ);
        code.push(W.IF, W.I64);
        if (isRem) emitLocalGet(code, L_ADDR);
        else emitI64Const(code, -1n);
        code.push(W.ELSE);
        if (!isUnsigned) {
          emitLocalGet(code, L_ADDR);
          emitI64Const(code, -9223372036854775808n);
          code.push(W.I64_EQ);
          emitLocalGet(code, L_TMPB);
          emitI64Const(code, -1n);
          code.push(W.I64_EQ);
          code.push(W.I32_AND);
          code.push(W.IF, W.I64);
          if (isRem) emitI64Const(code, 0n);
          else emitI64Const(code, -9223372036854775808n);
          code.push(W.ELSE);
          emitLocalGet(code, L_ADDR);
          emitLocalGet(code, L_TMPB);
          code.push(isRem ? W.I64_REM_S : W.I64_DIV_S);
          code.push(W.END);
        } else {
          emitLocalGet(code, L_ADDR);
          emitLocalGet(code, L_TMPB);
          code.push(isRem ? W.I64_REM_U : W.I64_DIV_U);
        }
        code.push(W.END);
        emitLocalSet(code, regLocal[d.rd]);
      }

      function emitDivRemW(d, isRem, isUnsigned) {
        if (d.rd === 0) return;
        emitLoadReg(d.rs1); code.push(W.I32_WRAP_I64); emitLocalSet(code, L_WA);
        emitLoadReg(d.rs2); code.push(W.I32_WRAP_I64); emitLocalSet(code, L_WB);
        emitLocalGet(code, L_WB);
        code.push(W.I32_EQZ);
        code.push(W.IF, W.I32);
        if (isRem) emitLocalGet(code, L_WA);
        else emitI32Const(code, -1);
        code.push(W.ELSE);
        if (!isUnsigned) {
          emitLocalGet(code, L_WA);
          emitI32Const(code, -2147483648);
          code.push(W.I32_EQ);
          emitLocalGet(code, L_WB);
          emitI32Const(code, -1);
          code.push(W.I32_EQ);
          code.push(W.I32_AND);
          code.push(W.IF, W.I32);
          if (isRem) emitI32Const(code, 0);
          else emitI32Const(code, -2147483648);
          code.push(W.ELSE);
          emitLocalGet(code, L_WA);
          emitLocalGet(code, L_WB);
          code.push(isRem ? W.I32_REM_S : W.I32_DIV_S);
          code.push(W.END);
        } else {
          emitLocalGet(code, L_WA);
          emitLocalGet(code, L_WB);
          code.push(isRem ? W.I32_REM_U : W.I32_DIV_U);
        }
        code.push(W.END);
        code.push(W.I64_EXTEND_I32_S);
        emitLocalSet(code, regLocal[d.rd]);
      }

      for (let k = 0; k < N; k++) {
        code.push(W.END); // closes $b_k -> open blocks: $b_{k+1}..$b_{N-1}, $fall_N, $dispatch, $exit
        const b = blocks[k];
        const dispatchDepthBase = N - k;
        const exitDepthBase = N - k + 1;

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
          code.push(W.BR); uleb(code, exitDepthBase + (extraDepth || 0));
        }

        function emitExitDyn(exitCode, stepInc, extraDepth) {
          // expects i64 exitPc on top of stack
          emitLocalSet(code, L_EXIT_PC);
          if (stepInc > 0) {
            emitLocalGet(code, L_STEP);
            emitI32Const(code, stepInc);
            code.push(W.I32_ADD);
            emitLocalSet(code, L_STEP);
          }
          emitI32Const(code, exitCode);
          emitLocalSet(code, L_EXIT_CODE);
          code.push(W.BR); uleb(code, exitDepthBase + (extraDepth || 0));
        }

        function emitJumpTo(targetPcBig, stepInc, isBackEdge, extraDepth) {
          const tidx = pcToIdx.get(targetPcBig);
          if (tidx === undefined) {
            emitExit(0, targetPcBig, stepInc, extraDepth);
            return;
          }
          // Update step
          emitLocalGet(code, L_STEP);
          emitI32Const(code, stepInc);
          code.push(W.I32_ADD);
          emitLocalTee(code, L_STEP);
          // Budget check
          emitLocalGet(code, L_BUDGET);
          code.push(W.I32_GE_U);
          code.push(W.IF, W.VOID);
          emitI64Const(code, targetPcBig);
          emitLocalSet(code, L_EXIT_PC);
          emitI32Const(code, 2);
          emitLocalSet(code, L_EXIT_CODE);
          code.push(W.BR); uleb(code, exitDepthBase + (extraDepth || 0) + 1);
          code.push(W.END);

          // Poll interrupts on backward edges or every 64 chained blocks
          emitLocalGet(code, L_IRQ_CNT);
          emitI32Const(code, 1);
          code.push(W.I32_ADD);
          emitLocalTee(code, L_IRQ_CNT);
          emitI32Const(code, isBackEdge ? 31 : IRQ_CHAIN_MASK);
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
          emitI64Const(code, targetPcBig);
          emitLocalSet(code, L_EXIT_PC);
          emitI32Const(code, 1);
          emitLocalSet(code, L_EXIT_CODE);
          code.push(W.BR); uleb(code, exitDepthBase + (extraDepth || 0) + 2);
          code.push(W.END);
          code.push(W.END);

          // Direct in-arena block chaining!
          emitI32Const(code, tidx);
          emitLocalSet(code, L_ENTRY);
          code.push(W.BR); uleb(code, dispatchDepthBase + (extraDepth || 0));
        }

        function emitTlbCheckOrBail(tlbOff, sz, insnPc, stepBefore) {
          if (sz > 1) {
            emitLocalGet(code, L_ADDR);
            code.push(W.I32_WRAP_I64);
            emitI32Const(code, 0xfff);
            code.push(W.I32_AND);
            emitI32Const(code, 4096 - sz);
            code.push(W.I32_GT_U);
            code.push(W.IF, W.VOID);
            emitExit(1, insnPc, stepBefore, 1);
            code.push(W.END);
          }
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

          emitMemOp(code, W.I64_LOAD, 3, abi.offEntVpn);
          emitLocalGet(code, L_ADDR);
          emitI64Const(code, 12n);
          code.push(W.I64_SHR_U);
          code.push(W.I64_NE);
          code.push(W.IF, W.VOID);
          emitExit(1, insnPc, stepBefore, 1);
          code.push(W.END);

          emitLocalGet(code, L_ENT);
          emitMemOp(code, W.I32_LOAD, 2, abi.offEntGen);
          emitLocalGet(code, L_TLB_GEN);
          code.push(W.I32_NE);
          code.push(W.IF, W.VOID);
          emitExit(1, insnPc, stepBefore, 1);
          code.push(W.END);

          emitLocalGet(code, L_ENT);
          emitMemOp(code, W.I32_LOAD, 2, abi.offEntPerm);
          emitLocalGet(code, L_D_PERM);
          code.push(W.I32_AND);
          code.push(W.I32_EQZ);
          code.push(W.IF, W.VOID);
          emitExit(1, insnPc, stepBefore, 1);
          code.push(W.END);

          emitLocalGet(code, L_ENT);
          emitMemOp(code, W.I32_LOAD, 2, abi.offEntHostPtr);
          emitLocalGet(code, L_ADDR);
          code.push(W.I32_WRAP_I64);
          emitI32Const(code, 0xfff);
          code.push(W.I32_AND);
          code.push(W.I32_ADD);
        }

        let ended = false;
        const insns = b.insns;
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
            case "DIV":   emitDivRem64(d, false, false); break;
            case "DIVU":  emitDivRem64(d, false, true); break;
            case "REM":   emitDivRem64(d, true, false); break;
            case "REMU":  emitDivRem64(d, true, true); break;
            case "SLT":   emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitLoadReg(d.rs2); code.push(W.I64_LT_S, W.I64_EXTEND_I32_U); }); break;
            case "SLTU":  emitStoreReg(d.rd, () => { emitLoadReg(d.rs1); emitLoadReg(d.rs2); code.push(W.I64_LT_U, W.I64_EXTEND_I32_U); }); break;
            case "ADDW":  emitBinW(d, W.I32_ADD); break;
            case "SUBW":  emitBinW(d, W.I32_SUB); break;
            case "SLLW":  emitBinW(d, W.I32_SHL); break;
            case "SRLW":  emitBinW(d, W.I32_SHR_U); break;
            case "SRAW":  emitBinW(d, W.I32_SHR_S); break;
            case "MULW":  emitBinW(d, W.I32_MUL); break;
            case "DIVW":  emitDivRemW(d, false, false); break;
            case "DIVUW": emitDivRemW(d, false, true); break;
            case "REMW":  emitDivRemW(d, true, false); break;
            case "REMUW": emitDivRemW(d, true, true); break;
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
              emitMemOp(code, loadOp, 0, 0);
              if (d.rd !== 0) emitLocalSet(code, regLocal[d.rd]);
              else code.push(W.DROP);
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
              if (d.inlined) break;
              if (d.rd) emitStoreReg(d.rd, () => emitI64Const(code, d.nextPc));
              if (d.rd === 1) {
                const ridx = pcToIdx.get(d.nextPc);
                if (ridx !== undefined) {
                  emitI64Const(code, d.nextPc);
                  emitLocalSet(code, L_RET_PC);
                  emitI32Const(code, ridx);
                  emitLocalSet(code, L_RET_IDX);
                }
              }
              emitJumpTo(d.target, i + 1, d.target <= d.pc, 0);
              ended = true;
              break;
            case "JALR":
              emitLoadReg(d.rs1);
              emitI64Const(code, d.imm);
              code.push(W.I64_ADD);
              emitI64Const(code, ~1n);
              code.push(W.I64_AND);
              if (d.rd) emitStoreReg(d.rd, () => emitI64Const(code, d.nextPc));
              // Fast 1-slot inline return predictor for `ret` (jalr x0, 0(ra))
              if (d.rd === 0 && d.rs1 === 1 && d.imm === 0n) {
                emitLocalTee(code, L_EXIT_PC);
                emitLocalGet(code, L_RET_PC);
                code.push(W.I64_EQ);
                emitLocalGet(code, L_RET_IDX);
                emitI32Const(code, 0);
                code.push(W.I32_GE_S);
                code.push(W.I32_AND);
                code.push(W.IF, W.VOID);
                // Update step & check budget
                emitLocalGet(code, L_STEP);
                emitI32Const(code, i + 1);
                code.push(W.I32_ADD);
                emitLocalTee(code, L_STEP);
                emitLocalGet(code, L_BUDGET);
                code.push(W.I32_GE_U);
                code.push(W.IF, W.VOID);
                emitI32Const(code, 2);
                emitLocalSet(code, L_EXIT_CODE);
                code.push(W.BR); uleb(code, exitDepthBase + 2);
                code.push(W.END);
                emitLocalGet(code, L_RET_IDX);
                emitLocalSet(code, L_ENTRY);
                emitI32Const(code, -1);
                emitLocalSet(code, L_RET_IDX);
                code.push(W.BR); uleb(code, dispatchDepthBase + 1);
                code.push(W.END);
                emitLocalGet(code, L_EXIT_PC);
              }
              emitExitDyn(0, i + 1, 0);
              ended = true;
              break;
            case "BEQ": case "BNE": case "BLT": case "BGE": case "BLTU": case "BGEU": {
              const cmp = { BEQ: W.I64_EQ, BNE: W.I64_NE, BLT: W.I64_LT_S, BGE: W.I64_GE_S, BLTU: W.I64_LT_U, BGEU: W.I64_GE_U }[d.op];
              emitLoadReg(d.rs1);
              emitLoadReg(d.rs2);
              code.push(cmp);
              code.push(W.IF, W.VOID);
              emitJumpTo(d.target, i + 1, d.target <= d.pc, 1);
              code.push(W.END);
              emitJumpTo(d.nextPc, i + 1, false, 0);
              ended = true;
              break;
            }
          }
        }
        if (!ended) {
          emitJumpTo(insns[insns.length - 1].nextPc, insns.length, false, 0);
        }
      }

      code.push(W.END); // end $fall_N
      // Default unreachable fallback
      emitI32Const(code, 0);
      emitLocalSet(code, L_EXIT_CODE);
      code.push(W.BR); uleb(code, 1); // break $exit
      code.push(W.END); // end $dispatch
      code.push(W.END); // end $exit

      // Epilogue: store dirty guest regs back to cpu->regs[]
      for (let r = 1; r < 32; r++) {
        if ((dirtyMask & (1 << r)) && regLocal[r] >= 0) {
          emitI32Const(code, cpu);
          emitLocalGet(code, regLocal[r]);
          emitMemOp(code, W.I64_STORE, 3, abi.offRegs + r * 8);
        }
      }
      emitI32Const(code, cpu);
      emitLocalGet(code, L_EXIT_PC);
      emitMemOp(code, W.I64_STORE, 3, abi.offPc);

      emitI32Const(code, cpu);
      emitI32Const(code, cpu);
      emitMemOp(code, W.I64_LOAD, 3, abi.offInstret);
      emitLocalGet(code, L_STEP);
      code.push(W.I64_EXTEND_I32_U, W.I64_ADD);
      emitLocalTee(code, L_ADDR);
      emitMemOp(code, W.I64_STORE, 3, abi.offInstret);
      emitI32Const(code, cpu);
      emitLocalGet(code, L_ADDR);
      emitMemOp(code, W.I64_STORE, 3, abi.offCycle);

      emitLocalGet(code, L_EXIT_CODE);
      code.push(W.END); // end func

      // Assemble Wasm module
      const localsDecl = [
        [2, W.I32], // $step, $exitCode
        [3, W.I64], // $exitPc, $addr/$tmpA, $tmpB
        [6, W.I32], // $ent, $tlbGen, $dPerm, $irqCnt, $wA, $wB
        [1, W.I64], // $retPc
        [1, W.I32], // $retIdx
      ];
      if (numGuestLocals > 0) localsDecl.push([numGuestLocals, W.I64]);

      const funcBody = [];
      uleb(funcBody, localsDecl.length);
      for (const [cnt, type] of localsDecl) { uleb(funcBody, cnt); funcBody.push(type); }
      for (let i = 0; i < code.length; i++) funcBody.push(code[i]);

      const typeBody = [1, 0x60, 2, W.I32, W.I32, 1, W.I32]; // (i32, i32) -> i32
      const importBody = [1, ...strBytes("env"), ...strBytes("memory"), 0x02, 0x00, 0x01];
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

      // Flatten raw instruction signature for fast FENCE.I revalidation
      const flatSig = [];
      for (let bi = 0; bi < blocks.length; bi++) {
        const rs = blocks[bi].rawSig;
        for (let i = 0; i < rs.length; i++) {
          flatSig.push(rs[i].pc >> 12n, Number(rs[i].pc & 0xfffn), rs[i].len, rs[i].word);
        }
      }
      try {
        const mod = new WebAssembly.Module(bytes);
        const inst = new WebAssembly.Instance(mod, { env: { memory: wasmExports.memory } });
        const slot = (hasHubAbi && freeSlots.length > 0) ? freeSlots.pop() : 0;
        const arena = {
          fn: inst.exports.run,
          priv,
          slot,
          blocks,
          pcToIdx,
          vpns,
          flatSig,
          needPaddrReval: false,
          needCodeReval: false,
          bytes: bytes.length,
          runs: 0,
        };
        if (arenas.length >= MAX_ARENAS) {
          // Evict least-used arena (LRU/LFU-style) instead of FIFO-evicting hot memcpy/strlen!
          let minIdx = 0;
          for (let i = 1; i < arenas.length; i++) {
            if (arenas[i].runs < arenas[minIdx].runs) minIdx = i;
          }
          dropArena(arenas[minIdx]);
        }
        if (slot) {
          arenaBySlot[slot] = arena;
          arenaTable.set(slot, arena.fn);
        }
        arenas.push(arena);
        for (let i = 0; i < blocks.length; i++) {
          const epc = blocks[i].entryPc;
          pcToArena.set(epc, { arena, idx: i });
          htInsert(epc, arena, i);
        }
        syncHubState();
        stats.arenas++;
        stats.blocks += blocks.length;
        stats.compileMs += performance.now() - t0;
        stats.totalBytes += bytes.length;
        return arena;
      } catch (e) {
        if (e instanceof EvalError || (e && e.name === "CompileError")) disabled = true;
        return null;
      }
    }

    function maybeCompilePending() {
      const needBatch = arenas.length >= ((MAX_ARENAS * 3) >>> 2) ? 1 : BATCH_SEEDS;
      if (disabled || pendingSeeds.length < needBatch) return;
      if (arenas.length >= MAX_ARENAS) {
        // Stop thrashing once arena budget is filled (keep compiled hot working set!)
        pendingSeeds.length = 0;
        pendingSet.clear();
        return;
      }
      if (KERNEL_ONLY && curPriv() === 0) return;
      const batch = pendingSeeds.splice(0, ARENA_SIZE);
      for (let i = 0; i < batch.length; i++) pendingSet.delete(batch[i]);
      compileArena(batch);
    }

    function flushPending() {
      if (disabled || pendingSeeds.length === 0) return;
      if (KERNEL_ONLY && curPriv() === 0) return;
      const batch = pendingSeeds.splice(0, ARENA_SIZE);
      for (let i = 0; i < batch.length; i++) pendingSet.delete(batch[i]);
      compileArena(batch);
    }

    // Precomputed Uint32Array word indices for zero-BigInt hot dispatch
    const wPriv = (abi.cpuPtr + abi.offPriv) >>> 2;
    const wPcLo = (abi.cpuPtr + abi.offPc) >>> 2;
    const wPcHi = wPcLo + 1;
    const wInsLo = (abi.cpuPtr + abi.offInstret) >>> 2;
    const wSeq = (abi.cpuPtr + abi.offFlushVaddrSeq) >>> 2;
    const wKGen = (abi.cpuPtr + abi.offJitKGen) >>> 2;

    function run(budget) {
      lastExec = 0;
      if (disabled) return 1;
      if (wasmExports.memory.buffer !== cachedBuf) viewDV();
      const u32m = cachedU32;
      if (u32m[wSeq] !== lastFlushVaddrSeq || u32m[wKGen] !== lastKGen) {
        syncInvalidations();
      }
      if (KERNEL_ONLY && u32m[wPriv] === 0) return 1;

      let rem = budget | 0;
      let hops = 0;
      while (rem > 0 && hops < 128) {
        const lo = u32m[wPcLo];
        const hi = u32m[wPcHi];
        const h = (((lo >>> 1) ^ (lo >>> 15) ^ Math.imul(hi, 2654435761)) >>> 0) & HT_MASK;
        const arena = htArena[h];
        if (!arena || htPcLo[h] !== lo || htPcHi[h] !== hi) return 1;
        if ((arena.needPaddrReval || arena.needCodeReval) && !revalidateArena(arena)) return 1;

        const b0 = u32m[wInsLo];
        const rc = arena.fn(htIdx[h], rem);
        const executed = (u32m[wInsLo] - b0) >>> 0;
        arena.runs++;
        lastExec += executed;
        rem -= executed;
        stats.arenaEntries++;
        stats.jitInsns += executed;

        if (rc === 0) {
          stats.exitsOk++;
          hops++;
          continue; // direct JS zero-BigInt hop to next arena!
        }
        if (rc === 2) {
          stats.exitsBudget++;
          return 2;
        }
        stats.exitsMiss++;
        return 1;
      }
      return rem <= 0 ? 2 : 0;
    }

    function recordMiss(interpSteps) {
      stats.misses++;
      stats.interpInsns += interpSteps;
      epochMisses++;
      if (epochMisses >= 2000000) {
        epochMisses = 0;
        for (let i = 0; i < arenas.length; i++) arenas[i].runs >>>= 1;
      }
      if (disabled || arenas.length >= MAX_ARENAS) return;
      if (wasmExports.memory.buffer !== cachedBuf) viewDV();
      if (KERNEL_ONLY && cachedU32[wPriv] === 0) return;
      const pc = readCpuPc();
      if (pcToArena.has(pc) || uncompilable.has(pc) || pendingSet.has(pc)) return;
      const h = (hotCounts.get(pc) || 0) + 1;
      if (h >= HOT_THRESHOLD) {
        hotCounts.delete(pc);
        pendingSet.add(pc);
        pendingSeeds.push(pc);
        maybeCompilePending();
      } else {
        if (hotCounts.size > 8192) hotCounts.clear();
        hotCounts.set(pc, h);
      }
    }

    function syncHubState() {
      if (!hubInst) return;
      const canCompile = (!disabled && arenas.length < MAX_ARENAS) ? 1 : 0;
      // Reserve last 25% of arenas for high-threshold (256-hit) late-boot hotspots (e.g. memcpy/strlen!)
      const thresh = arenas.length >= ((MAX_ARENAS * 3) >>> 2) ? Math.max(HOT_THRESHOLD * 16, 256) : HOT_THRESHOLD;
      hubInst.exports.set_state(curEpoch, FALLBACK_SLICE, KERNEL_ONLY ? 1 : 0, thresh, canCompile);
      hubInst.exports.set_sync(curEpoch, lastFlushVaddrSeq, lastKGen);
    }

    function buildHub() {
      if (!hasHubAbi) return null;
      const cpu = abi.cpuPtr;
      const pPcLo = cpu + abi.offPc;
      const pPcHi = pPcLo + 4;
      const pPriv = cpu + abi.offPriv;
      const pInsLo = cpu + abi.offInstret;
      const pSeq = cpu + abi.offFlushVaddrSeq;
      const pKGen = cpu + abi.offJitKGen;
      const htPtr = abi.htPtr;
      const mhPtr = abi.missHitsPtr;
      const htMask = abi.htMask;

      // Globals:
      //  0: gEpoch (i32)       4: gKernelOnly (i32)   7: gJitInsns (i64)
      //  1: gLastSeq (i32)     5: gHotThresh (i32)    8: gInterpInsns (i64)
      //  2: gLastKGen (i32)    6: gCanCompile (i32)   9: gEntries (i32)
      //  3: gFallbackSlice     10: gMisses (i32)
      const G_EPOCH = 0, G_SEQ = 1, G_KGEN = 2, G_SLICE = 3, G_KONLY = 4, G_HTHRESH = 5, G_CANCOMP = 6;
      const G_JIT_INS = 7, G_INT_INS = 8, G_ENTRIES = 9, G_MISSES = 10;

      // Function imports:
      //  0: c_run(i32)->i32
      //  1: js_on_flush()->void
      //  2: js_on_hot_pc(i32,i32)->void
      //  3: js_reval_arena(i32)->i32
      const F_CRUN = 0, F_FLUSH = 1, F_HOT = 2, F_REVAL = 3;

      // Locals of hub_run(budget):
      const L_BUDGET = 0, L_REM = 1, L_LO = 2, L_HI = 3, L_PTR = 4, L_SLOT = 5;
      const L_B0 = 6, L_RC = 7, L_SLICE = 8, L_MHPTR = 9, L_CNT = 10, L_EIDX = 11;

      const c = [];
      emitLocalGet(c, L_BUDGET);
      emitLocalSet(c, L_REM);

      c.push(W.BLOCK, W.VOID); // $done
      c.push(W.LOOP, W.VOID);  // $main

      // if (rem <= 0) return 0 (STATUS_OK / budget exhausted)
      emitLocalGet(c, L_REM);
      emitI32Const(c, 0);
      c.push(W.I32_LE_S);
      c.push(W.IF, W.VOID);
      emitI32Const(c, 0);
      c.push(W.RET);
      c.push(W.END);

      // Flush/sync check: (load(seq) != gSeq) || (load(kGen) != gKGen)
      emitI32Const(c, pSeq); emitMemOp(c, W.I32_LOAD, 2, 0);
      c.push(W.GLOBAL_GET); uleb(c, G_SEQ);
      c.push(W.I32_NE);
      emitI32Const(c, pKGen); emitMemOp(c, W.I32_LOAD, 2, 0);
      c.push(W.GLOBAL_GET); uleb(c, G_KGEN);
      c.push(W.I32_NE);
      c.push(W.I32_OR);
      c.push(W.IF, W.VOID);
      c.push(W.CALL); uleb(c, F_FLUSH);
      c.push(W.END);

      // Read pcLo, pcHi
      emitI32Const(c, pPcLo); emitMemOp(c, W.I32_LOAD, 2, 0); emitLocalSet(c, L_LO);
      emitI32Const(c, pPcHi); emitMemOp(c, W.I32_LOAD, 2, 0); emitLocalSet(c, L_HI);

      // ptr = htPtr + ((((lo >>> 1) ^ (lo >>> 15) ^ (hi * 2654435761)) & htMask) << 4)
      emitLocalGet(c, L_LO); emitI32Const(c, 1); c.push(W.I32_SHR_U);
      emitLocalGet(c, L_LO); emitI32Const(c, 15); c.push(W.I32_SHR_U);
      c.push(W.I32_XOR);
      emitLocalGet(c, L_HI); emitI32Const(c, 2654435761 | 0); c.push(W.I32_MUL);
      c.push(W.I32_XOR);
      emitI32Const(c, htMask); c.push(W.I32_AND);
      emitI32Const(c, 4); c.push(W.I32_SHL);
      emitI32Const(c, htPtr); c.push(W.I32_ADD);
      emitLocalSet(c, L_PTR);

      // Check kernelOnly: if (!gKOnly || priv != 0) try HT hit
      c.push(W.GLOBAL_GET); uleb(c, G_KONLY);
      c.push(W.I32_EQZ);
      emitI32Const(c, pPriv); emitMemOp(c, W.I32_LOAD, 2, 0);
      emitI32Const(c, 0); c.push(W.I32_NE);
      c.push(W.I32_OR);
      c.push(W.IF, W.VOID);
        // Check tag: pc_lo == lo && pc_hi == hi && (slot = u16(ptr+8)) != 0
        emitLocalGet(c, L_PTR); emitMemOp(c, W.I32_LOAD, 2, 0);
        emitLocalGet(c, L_LO); c.push(W.I32_EQ);
        emitLocalGet(c, L_PTR); emitMemOp(c, W.I32_LOAD, 2, 4);
        emitLocalGet(c, L_HI); c.push(W.I32_EQ);
        c.push(W.I32_AND);
        emitLocalGet(c, L_PTR); emitMemOp(c, W.I32_LOAD16_U, 1, 8);
        emitLocalTee(c, L_SLOT);
        emitI32Const(c, 0); c.push(W.I32_NE);
        c.push(W.I32_AND);
        c.push(W.IF, W.VOID);
          // Lazy epoch revalidation check!
          emitLocalGet(c, L_PTR); emitMemOp(c, W.I32_LOAD, 2, 12);
          c.push(W.GLOBAL_GET); uleb(c, G_EPOCH);
          c.push(W.I32_NE);
          c.push(W.IF, W.VOID);
            emitLocalGet(c, L_SLOT);
            c.push(W.CALL); uleb(c, F_REVAL);
            c.push(W.I32_EQZ);
            c.push(W.IF, W.VOID);
              // Reval failed or TLB cold -> fall through to c_run below (mark slot=0 local)
              emitI32Const(c, 0); emitLocalSet(c, L_SLOT);
            c.push(W.END);
          c.push(W.END);

          emitLocalGet(c, L_SLOT);
          c.push(W.IF, W.VOID);
            // Read entryIdx = u16(ptr+10)
            emitLocalGet(c, L_PTR); emitMemOp(c, W.I32_LOAD16_U, 1, 10);
            emitLocalSet(c, L_EIDX);
            // b0 = instret_lo
            emitI32Const(c, pInsLo); emitMemOp(c, W.I32_LOAD, 2, 0); emitLocalSet(c, L_B0);
            // rc = call_indirect(entryIdx, rem) [slot]
            emitLocalGet(c, L_EIDX);
            emitLocalGet(c, L_REM);
            emitLocalGet(c, L_SLOT);
            c.push(W.CALL_INDIRECT); uleb(c, 0); uleb(c, 0);
            emitLocalSet(c, L_RC);
            // executed = instret_lo - b0 -> reuse L_EIDX
            emitI32Const(c, pInsLo); emitMemOp(c, W.I32_LOAD, 2, 0);
            emitLocalGet(c, L_B0); c.push(W.I32_SUB);
            emitLocalSet(c, L_EIDX);
            // rem -= executed
            emitLocalGet(c, L_REM); emitLocalGet(c, L_EIDX); c.push(W.I32_SUB); emitLocalSet(c, L_REM);
            // stats: gJitInsns += executed; gEntries++
            c.push(W.GLOBAL_GET); uleb(c, G_JIT_INS);
            emitLocalGet(c, L_EIDX); c.push(W.I64_EXTEND_I32_U, W.I64_ADD);
            c.push(W.GLOBAL_SET); uleb(c, G_JIT_INS);
            c.push(W.GLOBAL_GET); uleb(c, G_ENTRIES);
            emitI32Const(c, 1); c.push(W.I32_ADD);
            c.push(W.GLOBAL_SET); uleb(c, G_ENTRIES);
            // if (rc == 0) br $main (ZERO-JS cross-arena hop!)
            emitLocalGet(c, L_RC);
            c.push(W.I32_EQZ);
            c.push(W.IF, W.VOID);
              c.push(W.BR); uleb(c, 4); // if(rc==0), if(slot), if(hit), if(konly), loop($main)
            c.push(W.END);
            // if (rc == 2 || rem <= 0) return 0 (STATUS_OK / budget exhausted)
            emitLocalGet(c, L_RC); emitI32Const(c, 2); c.push(W.I32_EQ);
            emitLocalGet(c, L_REM); emitI32Const(c, 0); c.push(W.I32_LE_S);
            c.push(W.I32_OR);
            c.push(W.IF, W.VOID);
              emitI32Const(c, 0); c.push(W.RET);
            c.push(W.END);
          c.push(W.END);
        c.push(W.END);
      c.push(W.END);

      // Cold miss -> check rem <= 0 before calling c_run
      emitLocalGet(c, L_REM); emitI32Const(c, 0); c.push(W.I32_LE_S);
      c.push(W.IF, W.VOID);
        emitI32Const(c, 0); c.push(W.RET);
      c.push(W.END);

      // Record hot miss if compiling & allowed
      c.push(W.GLOBAL_GET); uleb(c, G_CANCOMP);
      c.push(W.GLOBAL_GET); uleb(c, G_KONLY); c.push(W.I32_EQZ);
      emitI32Const(c, pPriv); emitMemOp(c, W.I32_LOAD, 2, 0); emitI32Const(c, 0); c.push(W.I32_NE);
      c.push(W.I32_OR);
      c.push(W.I32_AND);
      c.push(W.IF, W.VOID);
        // mhPtr = missHitsPtr + (((lo >>> 1) ^ hi) & 4095) * 2
        emitLocalGet(c, L_LO); emitI32Const(c, 1); c.push(W.I32_SHR_U);
        emitLocalGet(c, L_HI); c.push(W.I32_XOR);
        emitI32Const(c, 4095); c.push(W.I32_AND);
        emitI32Const(c, 1); c.push(W.I32_SHL);
        emitI32Const(c, mhPtr); c.push(W.I32_ADD);
        emitLocalTee(c, L_MHPTR);
        emitMemOp(c, W.I32_LOAD16_U, 1, 0);
        emitI32Const(c, 1); c.push(W.I32_ADD);
        emitLocalTee(c, L_CNT);
        c.push(W.GLOBAL_GET); uleb(c, G_HTHRESH);
        c.push(W.I32_GE_U);
        c.push(W.IF, W.VOID);
          emitLocalGet(c, L_MHPTR); emitI32Const(c, 0); emitMemOp(c, W.I32_STORE16, 1, 0);
          emitLocalGet(c, L_LO);
          emitLocalGet(c, L_HI);
          c.push(W.CALL); uleb(c, F_HOT);
        c.push(W.ELSE);
          emitLocalGet(c, L_MHPTR); emitLocalGet(c, L_CNT); emitMemOp(c, W.I32_STORE16, 1, 0);
        c.push(W.END);
      c.push(W.END);

      // slice = min(rem, gFallbackSlice)  (guaranteed >= 1!)
      emitLocalGet(c, L_REM);
      c.push(W.GLOBAL_GET); uleb(c, G_SLICE);
      c.push(W.I32_LT_S);
      c.push(W.IF, W.I32);
        emitLocalGet(c, L_REM);
      c.push(W.ELSE);
        c.push(W.GLOBAL_GET); uleb(c, G_SLICE);
      c.push(W.END);
      emitLocalSet(c, L_SLICE);

      // Direct Wasm->Wasm call to rv64emu.wasm::emu_run(slice)
      emitI32Const(c, pInsLo); emitMemOp(c, W.I32_LOAD, 2, 0); emitLocalSet(c, L_B0);
      emitLocalGet(c, L_SLICE);
      c.push(W.CALL); uleb(c, F_CRUN);
      emitLocalSet(c, L_RC);
      emitI32Const(c, pInsLo); emitMemOp(c, W.I32_LOAD, 2, 0);
      emitLocalGet(c, L_B0); c.push(W.I32_SUB);
      emitLocalSet(c, L_EIDX);
      emitLocalGet(c, L_REM); emitLocalGet(c, L_EIDX); c.push(W.I32_SUB); emitLocalSet(c, L_REM);
      c.push(W.GLOBAL_GET); uleb(c, G_INT_INS);
      emitLocalGet(c, L_EIDX); c.push(W.I64_EXTEND_I32_U, W.I64_ADD);
      c.push(W.GLOBAL_SET); uleb(c, G_INT_INS);
      c.push(W.GLOBAL_GET); uleb(c, G_MISSES);
      emitI32Const(c, 1); c.push(W.I32_ADD);
      c.push(W.GLOBAL_SET); uleb(c, G_MISSES);

      // if (rc != 0) return rc (WFI/POWEROFF/FAULT)
      emitLocalGet(c, L_RC);
      c.push(W.IF, W.VOID);
        emitLocalGet(c, L_RC); c.push(W.RET);
      c.push(W.END);

      // Continue main loop inside Wasm!
      c.push(W.BR); uleb(c, 0);
      c.push(W.END); // end $main
      c.push(W.END); // end $done
      emitI32Const(c, 0);
      c.push(W.END); // end hub_run

      // set_state(epoch, fallbackSlice, kernelOnly, hotThresh, canCompile)
      const fSetState = [];
      fSetState.push(0); // 0 locals
      emitLocalGet(fSetState, 0); fSetState.push(W.GLOBAL_SET); uleb(fSetState, G_EPOCH);
      emitLocalGet(fSetState, 1); fSetState.push(W.GLOBAL_SET); uleb(fSetState, G_SLICE);
      emitLocalGet(fSetState, 2); fSetState.push(W.GLOBAL_SET); uleb(fSetState, G_KONLY);
      emitLocalGet(fSetState, 3); fSetState.push(W.GLOBAL_SET); uleb(fSetState, G_HTHRESH);
      emitLocalGet(fSetState, 4); fSetState.push(W.GLOBAL_SET); uleb(fSetState, G_CANCOMP);
      fSetState.push(W.END);

      // set_sync(epoch, lastSeq, lastKGen)
      const fSetSync = [];
      fSetSync.push(0);
      emitLocalGet(fSetSync, 0); fSetSync.push(W.GLOBAL_SET); uleb(fSetSync, G_EPOCH);
      emitLocalGet(fSetSync, 1); fSetSync.push(W.GLOBAL_SET); uleb(fSetSync, G_SEQ);
      emitLocalGet(fSetSync, 2); fSetSync.push(W.GLOBAL_SET); uleb(fSetSync, G_KGEN);
      fSetSync.push(W.END);

      const localsDecl = [
        [11, W.I32], // L_REM..L_EIDX
      ];
      const fHub = [];
      uleb(fHub, localsDecl.length);
      for (const [cnt, t] of localsDecl) { uleb(fHub, cnt); fHub.push(t); }
      for (let i = 0; i < c.length; i++) fHub.push(c[i]);

      const typeBody = [
        7,
        0x60, 2, W.I32, W.I32, 1, W.I32,                               // 0: arena(idx,rem)->rc
        0x60, 1, W.I32, 1, W.I32,                                      // 1: hub_run / c_run
        0x60, 0, 0,                                                    // 2: js_on_flush
        0x60, 2, W.I32, W.I32, 0,                                      // 3: js_on_hot_pc
        0x60, 1, W.I32, 1, W.I32,                                      // 4: js_reval_arena
        0x60, 5, W.I32, W.I32, W.I32, W.I32, W.I32, 0,                 // 5: set_state
        0x60, 3, W.I32, W.I32, W.I32, 0,                               // 6: set_sync
      ];
      const importBody = [
        6,
        ...strBytes("env"), ...strBytes("memory"), 0x02, 0x00, 0x01,
        ...strBytes("env"), ...strBytes("table"), 0x01, 0x70, 0x00, ...(() => { const a = []; uleb(a, MAX_ARENAS + 2); return a; })(),
        ...strBytes("env"), ...strBytes("c_run"), 0x00, 1,
        ...strBytes("env"), ...strBytes("js_on_flush"), 0x00, 2,
        ...strBytes("env"), ...strBytes("js_on_hot_pc"), 0x00, 3,
        ...strBytes("env"), ...strBytes("js_reval_arena"), 0x00, 4,
      ];
      const funcSecBody = [3, 1, 5, 6];
      const globalBody = [11];
      for (let i = 0; i < 7; i++) globalBody.push(W.I32, 1, W.I32_CONST, 0, W.END);
      globalBody.push(W.I64, 1, W.I64_CONST, 0, W.END);
      globalBody.push(W.I64, 1, W.I64_CONST, 0, W.END);
      globalBody.push(W.I32, 1, W.I32_CONST, 0, W.END);
      globalBody.push(W.I32, 1, W.I32_CONST, 0, W.END);
      const exportBody = [
        7,
        ...strBytes("hub_run"), 0x00, 4,
        ...strBytes("set_state"), 0x00, 5,
        ...strBytes("set_sync"), 0x00, 6,
        ...strBytes("g_jit_insns"), 0x03, G_JIT_INS,
        ...strBytes("g_interp_insns"), 0x03, G_INT_INS,
        ...strBytes("g_entries"), 0x03, G_ENTRIES,
        ...strBytes("g_misses"), 0x03, G_MISSES,
      ];
      const codeBody = [3];
      for (const body of [fHub, fSetState, fSetSync]) {
        uleb(codeBody, body.length);
        for (let i = 0; i < body.length; i++) codeBody.push(body[i]);
      }

      const bytes = new Uint8Array([
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        ...section(0x01, typeBody),
        ...section(0x02, importBody),
        ...section(0x03, funcSecBody),
        ...section(0x06, globalBody),
        ...section(0x07, exportBody),
        ...section(0x0a, codeBody),
      ]);

      const mod = new WebAssembly.Module(bytes);
      const inst = new WebAssembly.Instance(mod, {
        env: {
          memory: wasmExports.memory,
          table: arenaTable,
          c_run: wasmExports.emu_run,
          js_on_flush: () => {
            viewDV();
            const seq = cachedU32[wSeq];
            const kGen = cachedU32[wKGen];
            if (seq !== lastFlushVaddrSeq) {
              const delta = (seq - lastFlushVaddrSeq) >>> 0;
              lastFlushVaddrSeq = seq;
              if (delta === 1) {
                const vpn = viewDV().getBigUint64(abi.cpuPtr + abi.offLastFlushVpn, true);
                for (let i = arenas.length - 1; i >= 0; i--) {
                  if (arenas[i].vpns.has(vpn)) dropArena(arenas[i]);
                }
                for (const pc of uncompilable) {
                  if ((pc >> 12n) === vpn) uncompilable.delete(pc);
                }
              } else {
                curEpoch = ((curEpoch + 1) >>> 0) || 1;
                for (let i = 0; i < arenas.length; i++) {
                  arenas[i].needPaddrReval = true;
                  arenas[i].needCodeReval = true;
                }
                uncompilable.clear();
                stats.flushes++;
              }
            }
            if (kGen !== lastKGen) {
              if (lastKGen !== 0) {
                curEpoch = ((curEpoch + 1) >>> 0) || 1;
                for (let i = 0; i < arenas.length; i++) arenas[i].needPaddrReval = true;
                stats.flushes++;
              }
              lastKGen = kGen;
            }
            hubInst.exports.set_sync(curEpoch, lastFlushVaddrSeq, lastKGen);
          },
          js_on_hot_pc: (lo, hi) => {
            if (disabled || arenas.length >= MAX_ARENAS) { syncHubState(); return; }
            const pc = (BigInt(lo >>> 0) | (BigInt(hi >>> 0) << 32n));
            if (pcToArena.has(pc) || uncompilable.has(pc) || pendingSet.has(pc)) return;
            pendingSet.add(pc);
            pendingSeeds.push(pc);
            maybeCompilePending();
          },
          js_reval_arena: (slot) => {
            const arena = arenaBySlot[slot];
            if (!arena) return 0;
            return revalidateArena(arena) ? 1 : 0;
          },
        },
      });
      return inst;
    }

    if (hasHubAbi) {
      viewDV();
      // Zero BSS arena hash table & miss counters on create
      new Uint8Array(wasmExports.memory.buffer, abi.htPtr, (abi.htMask + 1) * 16).fill(0);
      new Uint8Array(wasmExports.memory.buffer, abi.missHitsPtr, 4096 * 2).fill(0);
      lastKGen = cachedU32[wKGen];
      lastFlushVaddrSeq = cachedU32[wSeq];
      hubInst = buildHub();
      syncHubState();
    }

    function hubRun(budget) {
      if (!hubInst || disabled) return wasmExports.emu_run(budget);
      return hubInst.exports.hub_run(budget | 0);
    }

    function flush() {
      arenas.length = 0;
      pcToArena.clear();
      htArena.fill(null);
      htIdx.fill(-1);
      uncompilable.clear();
      hotCounts.clear();
      pendingSeeds.length = 0;
      pendingSet.clear();
      freeSlots.length = 0;
      for (let s = MAX_ARENAS; s >= 1; s--) freeSlots.push(s);
      arenaBySlot.fill(null);
      curEpoch = ((curEpoch + 1) >>> 0) || 1;
      if (hasHubAbi) {
        viewDV();
        new Uint8Array(wasmExports.memory.buffer, abi.htPtr, (abi.htMask + 1) * 16).fill(0);
        new Uint8Array(wasmExports.memory.buffer, abi.missHitsPtr, 4096 * 2).fill(0);
      }
      const dv = viewDV();
      lastKGen = dv.getUint32(abi.cpuPtr + abi.offJitKGen, true);
      lastFlushVaddrSeq = dv.getUint32(abi.cpuPtr + abi.offFlushVaddrSeq, true);
      syncHubState();
    }

    function getStats() {
      const jitIns = hubInst ? Number(hubInst.exports.g_jit_insns.value) : stats.jitInsns;
      const intIns = hubInst ? Number(hubInst.exports.g_interp_insns.value) : stats.interpInsns;
      const entries = hubInst ? (hubInst.exports.g_entries.value >>> 0) : stats.arenaEntries;
      const misses = hubInst ? (hubInst.exports.g_misses.value >>> 0) : stats.misses;
      const total = jitIns + intIns;
      const coveragePct = total > 0 ? +(jitIns * 100 / total).toFixed(1) : 0;
      return {
        ...stats,
        jitInsns: jitIns,
        interpInsns: intIns,
        arenaEntries: entries,
        misses,
        activeArenas: arenas.length,
        activeBlocks: pcToArena.size,
        coveragePct,
        disabled,
        hubActive: Boolean(hubInst),
      };
    }

    return {
      run,
      hubRun,
      recordMiss,
      compileArena,
      flushPending,
      flush,
      getStats,
      lastExecuted: () => lastExec,
      abi,
      readCpuPc,
      syncInvalidations,
    };
  }

  root.rvemuJitArena = { createArenaJit };
})(typeof self !== "undefined" ? self : globalThis);
