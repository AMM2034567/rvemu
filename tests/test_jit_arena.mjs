/* Bit-for-bit equivalence & speedup test suite for web/jit_arena.js (Stage 4A Code Arena DBT). */
import fs from "node:fs";
import assert from "node:assert/strict";
import vm from "node:vm";

vm.runInThisContext(fs.readFileSync("web/jit_arena.js", "utf8"), { filename: "web/jit_arena.js" });
const wasmBytes = fs.readFileSync("web/rv64emu.wasm");

function encR(f7, rs2, rs1, f3, rd, op) { return ((f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op) >>> 0; }
function encI(imm, rs1, f3, rd, op) { return (((imm & 0xfff) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op) >>> 0; }
function encS(imm, rs2, rs1, f3, op) { const u = imm & 0xfff; return (((u >>> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((u & 0x1f) << 7) | op) >>> 0; }
function encB(imm, rs2, rs1, f3) { const u = imm | 0; return ((((u >>> 12) & 1) << 31) | (((u >>> 5) & 0x3f) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (((u >>> 1) & 0xf) << 8) | (((u >>> 11) & 1) << 7) | 0x63) >>> 0; }
function encJ(imm, rd = 0) { const u = imm | 0; return ((((u >>> 20) & 1) << 31) | (((u >>> 1) & 0x3ff) << 21) | (((u >>> 11) & 1) << 20) | (((u >>> 12) & 0xff) << 12) | (rd << 7) | 0x6f) >>> 0; }
function poweroff() {
  return [
    ((0x100 << 12) | (5 << 7) | 0x37) >>> 0,       // lui t0, 0x100000
    ((0x5 << 12) | (6 << 7) | 0x37) >>> 0,         // lui t1, 0x5000
    encI(0x555, 6, 0, 6, 0x13),                    // addi t1, t1, 0x555
    encS(0, 6, 5, 2, 0x23),                        // sw t1, 0(t0)
  ];
}
function loadImm32(rd, val) {
  const hi = (val + 0x800) & 0xfffff000;
  const lo = val - hi;
  return [
    ((hi >>> 0) | (rd << 7) | 0x37) >>> 0,
    encI(lo, rd, 0, rd, 0x13),
    encI(32, rd, 1, rd, 0x13),
    encI(32, rd, 5, rd, 0x13),
  ];
}
function setupSv39(ex, ramPtr) {
  const dv = new DataView(ex.memory.buffer, ramPtr + 0x10000, 4096);
  dv.setBigUint64(2 * 8, (0x80000n << 10n) | 0xcfn, true);
  dv.setBigUint64(0 * 8, 0xcfn, true);
}
function makeTrampoline(body) {
  const prefix = [
    encI(8, 0, 0, 28, 0x13),
    encI(60, 28, 1, 28, 0x13),
    ((0x80010 << 12) | (29 << 7) | 0x37) >>> 0,
    encI(32, 29, 1, 29, 0x13),
    encI(44, 29, 5, 29, 0x13),
    encR(0, 29, 28, 6, 28, 0x33),
    encI(0, 28, 1, 0, 0x73) | (0x180 << 20),
    0x12000073, // sfence.vma
    0,
  ];
  prefix[prefix.length - 1] = encJ(0x100 - (prefix.length - 1) * 4, 0);
  return { prefix, body };
}

async function runProg(prog, useArena, opts = {}) {
  const { instance } = await WebAssembly.instantiate(wasmBytes, {
    env: { host_blk_read: () => 0, host_blk_write: () => 0, host_net_tx: () => {} },
  });
  const ex = instance.exports;
  assert.ok(ex.emu_init(16 * 1024 * 1024));
  const ramPtr = ex.emu_ram_ptr();
  setupSv39(ex, ramPtr);
  const dv = new DataView(ex.memory.buffer, ramPtr);
  for (let i = 0; i < prog.prefix.length; i++) dv.setUint32(0x200000 + i * 4, prog.prefix[i], true);
  for (let i = 0; i < prog.body.length; i++) dv.setUint32(0x200100 + i * 4, prog.body[i], true);
  ex.emu_reset(0x80200000, 0, 0, 0, 1);
  ex.emu_jit_set_enabled(0); // ZERO SW_BACK_EDGE probe tax!

  const arena = useArena ? globalThis.rvemuJitArena.createArenaJit(ex, { hotThreshold: 2, batchSeeds: 1, ...opts }) : null;
  const readIns = () => Number(BigInt(ex.emu_get_instret_lo() >>> 0) | (BigInt(ex.emu_get_instret_hi() >>> 0) << 32n));

  const t0 = performance.now();
  let st = 0;
  for (let iter = 0; iter < 10000; iter++) {
    if (useArena) {
      st = arena.hubRun(200000);
    } else {
      st = ex.emu_run(200000);
    }
    if (st === 2 || st === 4) break;
    if (st === 1) { ex.emu_advance_timer(100000); st = 0; }
  }
  const dt = (performance.now() - t0) / 1000;
  assert.equal(st, 2, `Expected poweroff (2), got ${st} pc=0x${(ex.emu_get_pc() >>> 0).toString(16)} cause=${ex.emu_get_fault_cause()} tval=0x${(ex.emu_get_fault_tval() >>> 0).toString(16)}`);
  const abi = new Uint32Array(ex.memory.buffer, ex.emu_jit_abi_ptr(), 32);
  const cpuDv = new DataView(ex.memory.buffer, abi[0]);
  const regs = [];
  for (let r = 0; r < 32; r++) regs.push(cpuDv.getBigUint64(abi[1] + r * 8, true));
  const memSnap = new Uint8Array(ex.memory.buffer.slice(ramPtr + 0x300000, ramPtr + 0x300100));
  return { regs, memSnap, steps: readIns(), dt, stats: arena ? arena.getStats() : null };
}

// Test 1: Diamond if/else multi-block CFG chained inside 1 Code Arena (500K iterations)
{
  const N = 500_000;
  const body = [
    ((N & 0xfffff000) | (10 << 7) | 0x37) >>> 0, // 0: lui a0, N_hi
    encI(N & 0xfff, 10, 0, 10, 0x13),            // 1: addi a0, a0, N_lo
    encI(0, 0, 0, 11, 0x13),                     // 2: a1 = even sum
    encI(1, 0, 0, 12, 0x13),                     // 3: a2 = odd acc
    // 4: loop head (diamond!)
    encI(1, 10, 7, 13, 0x13),                    // 4: andi a3, a0, 1
    encB(12, 0, 13, 1),                          // 5: bne a3, x0, odd (8)
    // 6: even branch
    encR(0, 10, 11, 0, 11, 0x33),                // 6: add a1, a1, a0
    encJ(12, 0),                                 // 7: j tail (10)
    // 8: odd branch
    encR(0, 10, 12, 4, 12, 0x33),                // 8: xor a2, a2, a0
    encI(3, 12, 0, 12, 0x1b),                    // 9: addiw a2, a2, 3
    // 10: tail
    encI(-1, 10, 0, 10, 0x13),                   // 10: a0 -= 1
    encB((4 - 11) * 4, 0, 10, 1),                // 11: bne a0, x0, loop (4)
    ...poweroff(),                               // 12
  ];
  const prog = makeTrampoline(body);
  const interp = await runProg(prog, false);
  const arena = await runProg(prog, true);
  assert.deepEqual(arena.regs, interp.regs, "Diamond CFG regs mismatch!");
  assert.equal(arena.steps, interp.steps, "Diamond CFG instret mismatch!");
  assert.ok(arena.stats.coveragePct > 90, `Expected >90% coverage, got ${arena.stats.coveragePct}%`);
  console.log(`PASS test_arena_diamond_cfg: interp=${(interp.steps/1e6/interp.dt).toFixed(1)} MIPS vs arena=${(arena.steps/1e6/arena.dt).toFixed(1)} MIPS [${(interp.dt/arena.dt).toFixed(2)}x] cov=${arena.stats.coveragePct}% arenas=${arena.stats.activeArenas} blocks=${arena.stats.activeBlocks}`);
}

// Test 2: Nested loops + JAL/JALR function call + memory array checksum
{
  const body = [
    ...loadImm32(10, 0x80300000),                // 0..3: a0 = 0x80300000
    encI(200, 0, 0, 11, 0x13),                   // 4: a1 = 200 outer
    encI(0, 0, 0, 12, 0x13),                     // 5: a2 = 0 sum
    // 6: outer loop
    encI(32, 0, 0, 13, 0x13),                    // 6: a3 = 32 inner
    encJ(6 * 4, 1),                              // 7: jal ra, helper (13)
    encI(-1, 11, 0, 11, 0x13),                   // 8: a1 -= 1
    encB((6 - 9) * 4, 0, 11, 1),                 // 9: bne a1, x0, outer (6)
    encJ(8 * 4, 0),                              // 10: j done (18)
    encI(0, 0, 0, 0, 0x13),                      // 11: nop
    encI(0, 0, 0, 0, 0x13),                      // 12: nop
    // 13: helper (stores/loads + inner loop + ret!)
    encS(0, 12, 10, 3, 0x23),                    // 13: sd a2, 0(a0)
    encI(0, 10, 3, 14, 0x03),                    // 14: ld a4, 0(a0)
    encR(0, 13, 14, 0, 12, 0x33),                // 15: add a2, a4, a3
    encI(-1, 13, 0, 13, 0x13),                   // 16: a3 -= 1
    encB((13 - 17) * 4, 0, 13, 1),               // 17: bne a3, x0, helper (13)
    encI(0, 1, 0, 0, 0x67),                      // 18? Wait: index 18 is done below!
  ];
  // Fix done index cleanly:
  body[10] = encJ(9 * 4, 0); // j done (19)
  body.push(...poweroff());  // 19..
  const prog = makeTrampoline(body);
  const interp = await runProg(prog, false);
  const arena = await runProg(prog, true);
  assert.deepEqual(arena.regs, interp.regs, "JAL/JALR nested loop regs mismatch!");
  assert.deepEqual(arena.memSnap, interp.memSnap, "JAL/JALR nested loop RAM mismatch!");
  assert.equal(arena.steps, interp.steps, "JAL/JALR nested loop instret mismatch!");
  console.log(`PASS test_arena_nested_jal_jalr: exact regs+RAM+instret (steps=${arena.steps}, cov=${arena.stats.coveragePct}%, blocks=${arena.stats.activeBlocks})`);
}

// Test 3: RV64M DIV/DIVU/REM/REMU/DIVW/DIVUW/REMW/REMUW including div-by-zero & INT_MIN / -1
{
  const body = [
    encI(1, 0, 0, 10, 0x13),                     // a0 = 1
    encI(63, 10, 1, 10, 0x13),                   // a0 = INT64_MIN
    encI(-1, 0, 0, 11, 0x13),                    // a1 = -1
    encI(0, 0, 0, 12, 0x13),                     // a2 = 0
    encI(37, 0, 0, 13, 0x13),                    // a3 = 37
    encI(-7, 0, 0, 14, 0x13),                    // a4 = -7
    encI(1, 0, 0, 15, 0x13),                     // a5 = 1
    encI(31, 15, 1, 15, 0x1b),                   // a5 = INT32_MIN (sext64)
    // 64-bit DIV/REM edge cases
    encR(1, 11, 10, 4, 16, 0x33),                // div  s0, INT64_MIN, -1  => INT64_MIN
    encR(1, 11, 10, 6, 17, 0x33),                // rem  s1, INT64_MIN, -1  => 0
    encR(1, 12, 13, 4, 18, 0x33),                // div  s2, 37, 0          => -1
    encR(1, 12, 13, 5, 19, 0x33),                // divu s3, 37, 0          => UINT64_MAX
    encR(1, 12, 13, 6, 20, 0x33),                // rem  s4, 37, 0          => 37
    encR(1, 12, 13, 7, 21, 0x33),                // remu s5, 37, 0          => 37
    encR(1, 14, 13, 4, 22, 0x33),                // div  s6, 37, -7         => -5
    encR(1, 14, 13, 6, 23, 0x33),                // rem  s7, 37, -7         => 2
    encR(1, 14, 13, 5, 24, 0x33),                // divu s8, 37, -7         => 0
    encR(1, 14, 13, 7, 25, 0x33),                // remu s9, 37, -7         => 37
    // 32-bit DIVW/REMW edge cases
    encR(1, 11, 15, 4, 26, 0x3b),                // divw  s10, INT32_MIN, -1 => INT32_MIN (sext)
    encR(1, 11, 15, 6, 27, 0x3b),                // remw  s11, INT32_MIN, -1 => 0
    encR(1, 12, 13, 4, 28, 0x3b),                // divw  t3, 37, 0          => -1
    encR(1, 12, 13, 6, 29, 0x3b),                // remw  t4, 37, 0          => 37
    encR(1, 14, 13, 5, 30, 0x3b),                // divuw t5, 37, -7         => 0
    encR(1, 14, 13, 7, 31, 0x3b),                // remuw t6, 37, -7         => 37
    ...poweroff(),
  ];
  const prog = makeTrampoline(body);
  // Pre-seed arena directly at 0x80200100 to guarantee arena compiles DIV/REM!
  const interp = await runProg(prog, false);
  const { instance } = await WebAssembly.instantiate(wasmBytes, {
    env: { host_blk_read: () => 0, host_blk_write: () => 0, host_net_tx: () => {} },
  });
  const ex = instance.exports;
  ex.emu_init(16 * 1024 * 1024);
  setupSv39(ex, ex.emu_ram_ptr());
  const dv = new DataView(ex.memory.buffer, ex.emu_ram_ptr());
  for (let i = 0; i < prog.prefix.length; i++) dv.setUint32(0x200000 + i * 4, prog.prefix[i], true);
  for (let i = 0; i < prog.body.length; i++) dv.setUint32(0x200100 + i * 4, prog.body[i], true);
  ex.emu_reset(0x80200000, 0, 0, 0, 1);
  ex.emu_jit_set_enabled(0);
  const aj = globalThis.rvemuJitArena.createArenaJit(ex);
  // Run trampoline prefix in C to enable Sv39, stopping right at 0x80200100
  ex.emu_run(prog.prefix.length);
  assert.equal(aj.readCpuPc(), 0x80200100n);
  // Fill i_tlb for 0x80200100 with 1 step, wait: run 1 step in C so i_tlb is populated
  ex.emu_run(1);
  const pcAfter1 = aj.readCpuPc();
  const a = aj.compileArena([pcAfter1]);
  assert.ok(a && a.blocks.length >= 1, "DIV/REM arena failed to compile!");
  const rc = aj.hubRun(1000);
  assert.ok(rc === 0 || rc === 1 || rc === 2);
  let st = rc;
  for (let i = 0; i < 10 && st !== 2; i++) st = ex.emu_run(1000);
  assert.equal(st, 2);
  const abi = new Uint32Array(ex.memory.buffer, ex.emu_jit_abi_ptr(), 32);
  const cpuDv = new DataView(ex.memory.buffer, abi[0]);
  const regs = [];
  for (let r = 0; r < 32; r++) regs.push(cpuDv.getBigUint64(abi[1] + r * 8, true));
  const steps = Number(BigInt(ex.emu_get_instret_lo() >>> 0) | (BigInt(ex.emu_get_instret_hi() >>> 0) << 32n));
  assert.deepEqual(regs, interp.regs, "DIV/REM edge-case regs mismatch!");
  assert.equal(steps, interp.steps, "DIV/REM instret mismatch!");
  console.log(`PASS test_arena_div_rem_edge_cases: exact 32 regs+instret (${aj.getStats().jitInsns} JIT insns)`);
}

// Test 4: FENCE.I self-modifying code inside a compiled Arena (rawSig detects change!)
{
  const body = [
    ...loadImm32(10, 0x80200100 + 11 * 4),       // 0..3: a0 = address of insn #11
    encI(0, 0, 0, 11, 0x13),                     // 4: a1 = 0 (iteration)
    encI(0, 0, 0, 12, 0x13),                     // 5: a2 = 0 (acc)
    encI(0x001, 0, 0, 13, 0x13),                 // 6: a3 = 1
    // 7: compute addi a2, a2, 5 encoding (0x00560613)
    ((0x560 << 12) | (14 << 7) | 0x37) >>> 0,    // 7: lui a4, 0x560000
    encI(0x613, 14, 0, 14, 0x13),                // 8: addi a4, a4, 0x613
    // 9: loop
    encI(1, 11, 0, 11, 0x13),                    // 9: a1++
    encI(1, 0, 0, 15, 0x13),                     // 10: a5 = 1
    encI(1, 12, 0, 12, 0x13),                    // 11: [PATCHED ON iter==3] addi a2, a2, 1 -> addi a2, a2, 5
    encI(3, 0, 0, 16, 0x13),                     // 12: a6 = 3
    encB(12, 16, 11, 1),                         // 13: bne a1, 3, skip (+12 -> 16)
    encS(0, 14, 10, 2, 0x23),                    // 14: sw a4, 0(a0)
    0x0000100f,                                  // 15: fence.i
    encI(6, 0, 0, 16, 0x13),                     // 16: a6 = 6
    encB((9 - 17) * 4, 16, 11, 1),               // 17: bne a1, 6, loop (9)
    ...poweroff(),                               // 18
  ];
  const prog = makeTrampoline(body);
  const interp = await runProg(prog, false);
  const arena = await runProg(prog, true, { hotThreshold: 1, fallbackSlice: 4 });
  assert.deepEqual(arena.regs, interp.regs, "FENCE.I SMC regs mismatch!");
  assert.equal(arena.steps, interp.steps, "FENCE.I SMC instret mismatch!");
  assert.equal(arena.regs[12], 18n, `Expected a2=18 (1+1+1+5+5+5), got ${arena.regs[12]}`);
  console.log(`PASS test_arena_fencei_smc: exact (a2=${arena.regs[12]}, steps=${arena.steps}, flushes=${arena.stats.flushes}, reval=${arena.stats.revalidated})`);
}

// Test 5: Cross-Arena call_indirect ping-pong via pure-Wasm $hub (ZERO JS bounce!)
{
  // Place fnA at 0x80200100 and fnB at 0x80200200, compile them into TWO separate arenas!
  const fnA = [
    ((50000 & 0xfffff000) | (10 << 7) | 0x37) >>> 0, // a0 = 50000
    encI(50000 & 0xfff, 10, 0, 10, 0x13),
    encI(0, 0, 0, 11, 0x13),                         // a1 = 0
    // loop @ +12:
    encI(1, 11, 0, 11, 0x13),                        // a1 += 1
    encJ(0x100 - 16, 1),                             // jal ra, fnB (0x80200200)
    encI(-1, 10, 0, 10, 0x13),                       // a0 -= 1
    encB(-12, 0, 10, 1),                             // bne a0, x0, loop
    ...poweroff(),
  ];
  const fnB = [
    encI(3, 11, 0, 11, 0x13),                        // a1 += 3
    encI(5, 11, 4, 11, 0x13),                        // a1 ^= 5
    encI(0, 1, 0, 0, 0x67),                          // ret
  ];
  const prefix = makeTrampoline([]).prefix;

  async function runTwo(useHub) {
    const { instance } = await WebAssembly.instantiate(wasmBytes, {
      env: { host_blk_read: () => 0, host_blk_write: () => 0, host_net_tx: () => {} },
    });
    const ex = instance.exports;
    ex.emu_init(16 * 1024 * 1024);
    setupSv39(ex, ex.emu_ram_ptr());
    const dv = new DataView(ex.memory.buffer, ex.emu_ram_ptr());
    for (let i = 0; i < prefix.length; i++) dv.setUint32(0x200000 + i * 4, prefix[i], true);
    for (let i = 0; i < fnA.length; i++) dv.setUint32(0x200100 + i * 4, fnA[i], true);
    for (let i = 0; i < fnB.length; i++) dv.setUint32(0x200200 + i * 4, fnB[i], true);
    ex.emu_reset(0x80200000, 0, 0, 0, 1);
    ex.emu_jit_set_enabled(0);
    let aj = null;
    if (useHub) {
      aj = globalThis.rvemuJitArena.createArenaJit(ex, { hotThreshold: 1, batchSeeds: 1, arenaSize: 1 });
      // Step trampoline to populate i_tlb for 0x80200100
      ex.emu_run(prefix.length + 1);
      aj.compileArena([0x80200100n]);
      aj.compileArena([0x80200200n]);
      assert.equal(aj.getStats().activeArenas, 2);
      assert.equal(aj.getStats().hubActive, true);
    }
    const t0 = performance.now();
    let st = 0;
    for (let i = 0; i < 2000; i++) {
      st = useHub ? aj.hubRun(200000) : ex.emu_run(200000);
      if (st === 2 || st === 4) break;
    }
    const dt = (performance.now() - t0) / 1000;
    assert.equal(st, 2, `Expected poweroff, got ${st}`);
    const abi = new Uint32Array(ex.memory.buffer, ex.emu_jit_abi_ptr(), 36);
    const cpuDv = new DataView(ex.memory.buffer, abi[0]);
    const regs = [];
    for (let r = 0; r < 32; r++) regs.push(cpuDv.getBigUint64(abi[1] + r * 8, true));
    const steps = Number(BigInt(ex.emu_get_instret_lo() >>> 0) | (BigInt(ex.emu_get_instret_hi() >>> 0) << 32n));
    return { regs, steps, dt, stats: aj ? aj.getStats() : null };
  }

  const interp = await runTwo(false);
  const hub = await runTwo(true);
  assert.deepEqual(hub.regs, interp.regs, "Cross-arena hub regs mismatch!");
  assert.equal(hub.steps, interp.steps, "Cross-arena hub instret mismatch!");
  console.log(`PASS test_hub_cross_arena: exact regs+instret interp=${(interp.steps/1e6/interp.dt).toFixed(1)} MIPS vs hub=${(hub.steps/1e6/hub.dt).toFixed(1)} MIPS [${(interp.dt/hub.dt).toFixed(2)}x] entries=${hub.stats.arenaEntries} cov=${hub.stats.coveragePct}%`);
}

console.log("ALL STAGE 4B HUB + ARENA TESTS PASSED!");
