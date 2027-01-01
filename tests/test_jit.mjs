/* Bit-for-bit equivalence & V8 speedup test for web/jit.js (RV64IM(C) -> Wasm JIT). */
import fs from "node:fs";
import assert from "node:assert/strict";
import vm from "node:vm";

// Load UMD/global web/jit.js
const jitCode = fs.readFileSync("web/jit.js", "utf8");
vm.runInThisContext(jitCode, { filename: "web/jit.js" });
const wasmBytes = fs.readFileSync("web/rv64emu.wasm");

function encR(f7, rs2, rs1, f3, rd, op) { return ((f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op) >>> 0; }
function encI(imm, rs1, f3, rd, op) { return (((imm & 0xfff) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op) >>> 0; }
function encS(imm, rs2, rs1, f3, op) { const u = imm & 0xfff; return (((u >>> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((u & 0x1f) << 7) | op) >>> 0; }
function encB(imm, rs2, rs1, f3) { const u = imm | 0; return ((((u >>> 12) & 1) << 31) | (((u >>> 5) & 0x3f) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (((u >>> 1) & 0xf) << 8) | (((u >>> 11) & 1) << 7) | 0x63) >>> 0; }
function poweroff() {
  // lui t0, 0x100; addi t1, x0, 0x5555 (via lui+addi); sw t1, 0(t0)
  return [
    ((0x100 << 12) | (5 << 7) | 0x37) >>> 0,       // lui x5, 0x100000
    ((0x5 << 12) | (6 << 7) | 0x37) >>> 0,         // lui x6, 0x5000
    encI(0x555, 6, 0, 6, 0x13),                    // addi x6, x6, 0x555
    encS(0, 6, 5, 2, 0x23),                        // sw x6, 0(x5)
  ];
}

// Build a minimal Sv39 identity-mapped 1 GiB leaf PTE page table at 0x80010000
function setupSv39(ex, memU8, ramPtr) {
  const ptOff = 0x10000;
  const dv = new DataView(ex.memory.buffer, ramPtr + ptOff, 4096);
  // vpn[2]=2 (0x80000000..0xBFFFFFFF) -> ppn=0x80000 (1 GiB superpage), R/W/X/V/A/D
  const pte = ((0x80000n << 10n) | 0xcfn);
  dv.setBigUint64(2 * 8, pte, true);
  // vpn[2]=0 (0x00000000..0x3FFFFFFF) -> ppn=0x0 (MMIO: syscon at 0x100000)
  dv.setBigUint64(0 * 8, 0xcfn, true);
}

function makeTrampolineWithSatp(bodyWords) {
  // Enable Sv39 satp = (8 << 60) | 0x80010 at 0x80200000, jump to body at 0x80200100
  const prefix = [
    encI(8, 0, 0, 28, 0x13),          // addi x28, x0, 8
    encI(60, 28, 1, 28, 0x13),        // slli x28, x28, 60
    ((0x80010 << 12) | (29 << 7) | 0x37) >>> 0, // lui x29, 0x80010000 (sext)
    encI(32, 29, 1, 29, 0x13),        // slli x29, x29, 32
    encI(44, 29, 5, 29, 0x13),        // srli x29, x29, 44 -> 0x0000000000080010
    encR(0, 29, 28, 6, 28, 0x33),     // or x28, x28, x29
    encI(0, 28, 1, 0, 0x73) | (0x180 << 20), // csrw satp, x28
    0x12000073,                       // sfence.vma
    0,                                // jal replaced below
  ];
  // Compute exact JAL from prefix[7] (offset 28) to 0x100
  const rel = 0x100 - (prefix.length - 1) * 4;
  prefix[prefix.length - 1] = (((rel & 0x100000) << 11) | ((rel & 0x7fe) << 20) | ((rel & 0x800) << 9) | (rel & 0xff000) | 0x6f) >>> 0;
  return { prefix, body: bodyWords };
}

async function runProg(prog, useJit, maxBudget = 100000000) {
  const { instance } = await WebAssembly.instantiate(wasmBytes, {
    env: { host_blk_read: () => 0, host_blk_write: () => 0, host_net_tx: () => {} },
  });
  const ex = instance.exports;
  assert.ok(ex.emu_init(16 * 1024 * 1024));
  const memU8 = new Uint8Array(ex.memory.buffer);
  const ramPtr = ex.emu_ram_ptr();
  setupSv39(ex, memU8, ramPtr);

  const dv = new DataView(ex.memory.buffer, ramPtr);
  for (let i = 0; i < prog.prefix.length; i++) dv.setUint32(0x200000 + i * 4, prog.prefix[i], true);
  for (let i = 0; i < prog.body.length; i++) dv.setUint32(0x200100 + i * 4, prog.body[i], true);

  ex.emu_reset(0x80200000, 0, 0, 0, 1);
  const jit = useJit ? globalThis.rvemuJit.createJit(ex) : null;
  if (ex.emu_jit_set_enabled) ex.emu_jit_set_enabled(useJit ? 1 : 0);

  const t0 = performance.now();
  let steps = 0;
  for (let iter = 0; iter < 10000; iter++) {
    let st = 0;
    if (useJit) {
      const jr = jit.runChain(200000);
      if (jr === 2) st = 0;
      else {
        st = ex.emu_run(200000);
        if (st === 5) { jit.handleJitReq(200000); st = 0; }
      }
    } else {
      st = ex.emu_run(200000);
    }
    const insn = Number(BigInt(ex.emu_get_instret_lo() >>> 0) | (BigInt(ex.emu_get_instret_hi() >>> 0) << 32n));
    steps = insn;
    if (st === 2 || st === 4 || insn >= maxBudget) {
      assert.equal(st, 2, `Expected poweroff (2), got status=${st} cause=0x${ex.emu_get_fault_cause().toString(16)} tval=0x${(ex.emu_get_fault_tval()>>>0).toString(16)} pc=0x${(ex.emu_get_pc()>>>0).toString(16)} insn=${insn}`);
      break;
    }
  }
  const dt = (performance.now() - t0) / 1000;
  const abiPtr = ex.emu_jit_abi_ptr();
  const abi = new Uint32Array(ex.memory.buffer, abiPtr, 26);
  const cpuDv = new DataView(ex.memory.buffer, abi[0]);
  const regs = [];
  for (let r = 0; r < 32; r++) regs.push(cpuDv.getBigUint64(abi[1] + r * 8, true));
  const memSnap = new Uint8Array(ex.memory.buffer.slice(ramPtr + 0x300000, ramPtr + 0x300100));
  return { regs, memSnap, steps, dt, stats: jit ? jit.getStats() : null };
}

// Test 1: Tight compute loop (2M iters x 7 insns = 14M insns): ADD, ADDI, ADDIW, MUL, MULW, SLLI, BNE
{
  const N = 2_000_000;
  const body = [
    ((N & 0xfffff000) | (10 << 7) | 0x37) >>> 0, // lui a0, N_hi
    encI(N & 0xfff, 10, 0, 10, 0x13),            // addi a0, a0, N_lo
    encI(1, 0, 0, 11, 0x13),                     // addi a1, x0, 1 (acc)
    encI(3, 0, 0, 12, 0x13),                     // addi a2, x0, 3 (mul)
    encI(0, 0, 0, 13, 0x13),                     // addi a3, x0, 0 (accw)
    // loop @ +20 (5 insns):
    encR(0, 10, 11, 0, 11, 0x33),                // add a1, a1, a0
    encR(1, 12, 11, 0, 11, 0x33),                // mul a1, a1, a2
    encR(1, 10, 13, 0, 13, 0x3b),                // mulw a3, a3, a0
    encI(1, 13, 0, 13, 0x1b),                    // addiw a3, a3, 1
    encI(1, 11, 4, 11, 0x13),                    // xori a1, a1, 1
    encI(-1, 10, 0, 10, 0x13),                   // addi a0, a0, -1
    encB(-24, 0, 10, 1),                         // bne a0, x0, loop (-24)
    ...poweroff(),
  ];
  const prog = makeTrampolineWithSatp(body);
  const interp = await runProg(prog, false);
  const jitted = await runProg(prog, true);
  assert.deepEqual(jitted.regs, interp.regs, "Compute loop register mismatch!");
  assert.equal(jitted.steps, interp.steps, "Compute loop instret mismatch!");
  const mInterp = (interp.steps / 1e6 / interp.dt).toFixed(1);
  const mJit = (jitted.steps / 1e6 / jitted.dt).toFixed(1);
  console.log(`PASS test_jit_compute_loop: interp=${mInterp} MIPS (${interp.dt.toFixed(3)}s) vs JIT=${mJit} MIPS (${jitted.dt.toFixed(3)}s) [${(jitted.dt > 0 ? interp.dt / jitted.dt : 0).toFixed(2)}x] stats=${JSON.stringify(jitted.stats)}`);
}

// Test 2: Memory loads/stores loop (LB/LBU/LH/LHU/LW/LWU/LD/SB/SH/SW/SD) + sign extension
{
  const body = [
    ((0x80300 << 12) | (10 << 7) | 0x37) >>> 0,  // lui a0, 0x80300000 (sext)
    encI(32, 10, 1, 10, 0x13),                   // slli a0, a0, 32
    encI(32, 10, 5, 10, 0x13),                   // srli a0, a0, 32 -> 0x80300000
    encI(16, 0, 0, 11, 0x13),                    // addi a1, x0, 16 (iters)
    encI(-3, 0, 0, 12, 0x13),                    // addi a2, x0, -3 (0xfff...fd)
    encI(0, 0, 0, 13, 0x13),                     // addi a3, x0, 0 (checksum)
    // loop @ +16:
    encS(0, 12, 10, 0, 0x23),                    // sb a2, 0(a0)
    encS(2, 12, 10, 1, 0x23),                    // sh a2, 2(a0)
    encS(4, 12, 10, 2, 0x23),                    // sw a2, 4(a0)
    encS(8, 12, 10, 3, 0x23),                    // sd a2, 8(a0)
    encI(0, 10, 0, 14, 0x03),                    // lb a4, 0(a0)
    encI(0, 10, 4, 15, 0x03),                    // lbu a5, 0(a0)
    encI(2, 10, 1, 16, 0x03),                    // lh a6, 2(a0)
    encI(2, 10, 5, 17, 0x03),                    // lhu a7, 2(a0)
    encI(4, 10, 2, 18, 0x03),                    // lw s2, 4(a0)
    encI(4, 10, 6, 19, 0x03),                    // lwu s3, 4(a0)
    encI(8, 10, 3, 20, 0x03),                    // ld s4, 8(a0)
    encR(0, 14, 13, 4, 13, 0x33),                // xor a3, a3, a4
    encR(0, 15, 13, 0, 13, 0x33),                // add a3, a3, a5
    encR(0, 16, 13, 0, 13, 0x33),                // add a3, a3, a6
    encR(0, 17, 13, 0, 13, 0x33),                // add a3, a3, a7
    encR(0, 18, 13, 0, 13, 0x33),                // add a3, a3, s2
    encR(0, 19, 13, 0, 13, 0x33),                // add a3, a3, s3
    encR(0, 20, 13, 0, 13, 0x33),                // add a3, a3, s4
    encI(1, 12, 0, 12, 0x13),                    // addi a2, a2, 1
    encI(-1, 11, 0, 11, 0x13),                   // addi a1, a1, -1
    encB(-80, 0, 11, 1),                         // bne a1, x0, loop (-80)
    // Wait: loop has 20 insns * 4 = 80 bytes -> offset -80 is exact!
    ...poweroff(),
  ];
  const prog = makeTrampolineWithSatp(body);
  const interp = await runProg(prog, false);
  const jitted = await runProg(prog, true);
  assert.deepEqual(jitted.regs, interp.regs, "Mem loop register mismatch!");
  assert.deepEqual(jitted.memSnap, interp.memSnap, "Mem loop RAM mismatch!");
  assert.equal(jitted.steps, interp.steps, "Mem loop instret mismatch!");
  console.log(`PASS test_jit_mem_loop: regs+RAM+instret 100% identical (steps=${jitted.steps})`);
}

// Test 3: Memory loop benchmark (500K iterations of load+add+store array sum)
{
  const N = 500_000;
  const body = [
    ((0x80300 << 12) | (10 << 7) | 0x37) >>> 0,  // lui a0, 0x80300000 (sext)
    encI(32, 10, 1, 10, 0x13),                   // slli a0, a0, 32
    encI(32, 10, 5, 10, 0x13),                   // srli a0, a0, 32 -> 0x80300000
    ((N & 0xfffff000) | (11 << 7) | 0x37) >>> 0, // lui a1, N_hi
    encI(N & 0xfff, 11, 0, 11, 0x13),            // addi a1, a1, N_lo
    encI(7, 0, 0, 12, 0x13),                     // addi a2, x0, 7
    // loop @ +16:
    encI(0, 10, 3, 13, 0x03),                    // ld a3, 0(a0)
    encR(0, 12, 13, 0, 13, 0x33),                // add a3, a3, a2
    encS(0, 13, 10, 3, 0x23),                    // sd a3, 0(a0)
    encI(8, 10, 3, 14, 0x03),                    // ld a4, 8(a0)
    encR(0, 13, 14, 4, 14, 0x33),                // xor a4, a4, a3
    encS(8, 14, 10, 3, 0x23),                    // sd a4, 8(a0)
    encI(-1, 11, 0, 11, 0x13),                   // addi a1, a1, -1
    encB(-28, 0, 11, 1),                         // bne a1, x0, loop (-28)
    ...poweroff(),
  ];
  const prog = makeTrampolineWithSatp(body);
  const interp = await runProg(prog, false);
  const jitted = await runProg(prog, true);
  assert.deepEqual(jitted.regs, interp.regs, "Mem bench register mismatch!");
  assert.deepEqual(jitted.memSnap, interp.memSnap, "Mem bench RAM mismatch!");
  assert.equal(jitted.steps, interp.steps, "Mem bench instret mismatch!");
  const mInterp = (interp.steps / 1e6 / interp.dt).toFixed(1);
  const mJit = (jitted.steps / 1e6 / jitted.dt).toFixed(1);
  console.log(`PASS test_jit_mem_bench: interp=${mInterp} MIPS (${interp.dt.toFixed(3)}s) vs JIT=${mJit} MIPS (${jitted.dt.toFixed(3)}s) [${(interp.dt / jitted.dt).toFixed(2)}x]`);
}

console.log("ALL JIT TESTS PASSED!");
