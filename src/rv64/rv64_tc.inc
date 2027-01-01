/* Tail-call threaded dispatch interpreter for RV64GC (compiled with -DRV64_TAILCALL -mtail-call).
 * Each opcode handler ends with its own `musttail` return_call_indirect so V8 TurboFan
 * and hardware BTBs get per-opcode indirect branch prediction. */

#define TC_ARGS rv64_state_t *cpu, uint64_t pc, rv64_dcache_entry_t *ent, uint32_t rem, uint32_t igen
typedef rv64_status_t (*rv64_tc_fn)(TC_ARGS);

static const rv64_tc_fn g_tc_tbl[64];

static inline uint32_t tc_cur_igen(const rv64_state_t *cpu) {
    return (cpu->priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
}

static inline void tc_sync(rv64_state_t *cpu, uint32_t rem) {
    uint32_t done = cpu->tc_rem_base - rem;
    cpu->instret += done;
    cpu->cycle = cpu->instret;
    cpu->tc_rem_base = rem;
}

static __attribute__((noinline)) rv64_status_t tc_miss(TC_ARGS);
static __attribute__((noinline)) rv64_status_t tc_irq(TC_ARGS);
static __attribute__((noinline)) bool tc_load_slow(rv64_state_t *cpu, uint64_t pc, const rv64_dcache_entry_t *ent,
                                                   uint32_t *rem_p, uint32_t *igen_p,
                                                   uint64_t addr, uint32_t sz, uint32_t is_signed, uint64_t *npc_out);
static __attribute__((noinline)) bool tc_store_slow(rv64_state_t *cpu, uint64_t pc, const rv64_dcache_entry_t *ent,
                                                    uint32_t *rem_p, uint32_t *igen_p,
                                                    uint64_t addr, uint32_t sz, uint64_t val, uint64_t *npc_out);

#define TC_DISPATCH(npc, nrem, nigen) do { \
    rv64_dcache_entry_t *_ne = cpu->dcache + (((npc) >> 1u) & RV64_DCACHE_MASK); \
    if (RV64_LIKELY(_ne->tag == (npc) && _ne->gen == (nigen) && _ne->priv == (uint8_t)cpu->priv)) { \
        __attribute__((musttail)) return g_tc_tbl[_ne->op](cpu, (npc), _ne, (nrem), (nigen)); \
    } \
    __attribute__((musttail)) return tc_miss(cpu, (npc), _ne, (nrem), (nigen)); \
} while (0)

#define TC_NEXT(npc) do { \
    if (RV64_UNLIKELY(--rem == 0u)) { \
        cpu->pc = (npc); tc_sync(cpu, rem); return cpu->status; \
    } \
    TC_DISPATCH((npc), rem, igen); \
} while (0)

#define TC_NEXT_BR(npc) do { \
    if (RV64_UNLIKELY(--rem == 0u)) { \
        cpu->pc = (npc); tc_sync(cpu, rem); return cpu->status; \
    } \
    if (RV64_UNLIKELY((rem & 63u) == 0u && (cpu->mip & cpu->mie) != 0u)) { \
        __attribute__((musttail)) return tc_irq(cpu, (npc), ent, rem, igen); \
    } \
    TC_DISPATCH((npc), rem, igen); \
} while (0)

static __attribute__((noinline)) rv64_status_t tc_irq(TC_ARGS) {
    (void)ent;
    cpu->pc = pc;
    tc_sync(cpu, rem);
    if (check_interrupts(cpu)) {
        if (cpu->status != RV64_STATUS_OK) return cpu->status;
        pc = cpu->pc;
        igen = tc_cur_igen(cpu);
    }
    TC_DISPATCH(pc, rem, igen);
}

static __attribute__((noinline)) rv64_status_t tc_miss(TC_ARGS) {
    if (RV64_UNLIKELY((cpu->mip & cpu->mie) != 0u && (rem & 63u) == 0u)) {
        cpu->pc = pc;
        tc_sync(cpu, rem);
        if (check_interrupts(cpu)) {
            if (cpu->status != RV64_STATUS_OK) return cpu->status;
            pc = cpu->pc;
            igen = tc_cur_igen(cpu);
            ent = cpu->dcache + ((pc >> 1u) & RV64_DCACHE_MASK);
            if (ent->tag == pc && ent->gen == igen && ent->priv == (uint8_t)cpu->priv) {
                __attribute__((musttail)) return g_tc_tbl[ent->op](cpu, pc, ent, rem, igen);
            }
        }
    }

    if (RV64_UNLIKELY(pc & 1ull)) {
        tc_sync(cpu, rem);
        take_trap(cpu, RV64_CAUSE_INSTR_MISALIGNED, pc, pc);
        if (cpu->status != RV64_STATUS_OK) return cpu->status;
        pc = cpu->pc;
        igen = tc_cur_igen(cpu);
        TC_DISPATCH(pc, rem, igen);
    }

    uint16_t lo = 0, hi = 0;
    uint32_t off = (uint32_t)(pc & 0xFFFull);
    uint8_t *page_ptr = rv64_fetch_page_fast(cpu, pc);
    uint32_t raw = 0, insn = 0;
    uint8_t len = 0;

    if (RV64_LIKELY(page_ptr != NULL && off <= 4092u)) {
        lo = (uint16_t)rv64_ld_le(page_ptr + off, 2);
        if ((lo & 3u) != 3u) {
            insn = rv64_decompress(lo);
            if (RV64_UNLIKELY(insn == 0u)) {
                rem--;
                tc_sync(cpu, rem);
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, lo, pc);
                if (cpu->status != RV64_STATUS_OK) return cpu->status;
                if (rem == 0u) return cpu->status;
                pc = cpu->pc;
                igen = tc_cur_igen(cpu);
                TC_DISPATCH(pc, rem, igen);
            }
            raw = lo; len = 2;
        } else {
            hi = (uint16_t)rv64_ld_le(page_ptr + off + 2u, 2);
            raw = (uint32_t)lo | ((uint32_t)hi << 16);
            insn = raw; len = 4;
        }
    } else {
        uint64_t cause = 0;
        if (!rv64_vfetch16(cpu, pc, &lo, &cause)) {
            tc_sync(cpu, rem);
            take_trap(cpu, cause, pc, pc);
            if (cpu->status != RV64_STATUS_OK) return cpu->status;
            pc = cpu->pc;
            igen = tc_cur_igen(cpu);
            TC_DISPATCH(pc, rem, igen);
        }
        if ((lo & 3u) != 3u) {
            insn = rv64_decompress(lo);
            if (RV64_UNLIKELY(insn == 0u)) {
                rem--;
                tc_sync(cpu, rem);
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, lo, pc);
                if (cpu->status != RV64_STATUS_OK) return cpu->status;
                if (rem == 0u) return cpu->status;
                pc = cpu->pc;
                igen = tc_cur_igen(cpu);
                TC_DISPATCH(pc, rem, igen);
            }
            raw = lo; len = 2;
        } else {
            if (!rv64_vfetch16(cpu, pc + 2u, &hi, &cause)) {
                tc_sync(cpu, rem);
                take_trap(cpu, cause, pc + 2u, pc);
                if (cpu->status != RV64_STATUS_OK) return cpu->status;
                pc = cpu->pc;
                igen = tc_cur_igen(cpu);
                TC_DISPATCH(pc, rem, igen);
            }
            raw = (uint32_t)lo | ((uint32_t)hi << 16);
            insn = raw; len = 4;
        }
    }

    rv64_decode_uop(ent, pc, insn, raw, len, igen, (uint8_t)cpu->priv);
    __attribute__((musttail)) return g_tc_tbl[ent->op](cpu, pc, ent, rem, igen);
}

static __attribute__((noinline)) bool tc_load_slow(rv64_state_t *cpu, uint64_t pc, const rv64_dcache_entry_t *ent,
                                                   uint32_t *rem_p, uint32_t *igen_p,
                                                   uint64_t addr, uint32_t sz, uint32_t is_signed, uint64_t *npc_out) {
    uint64_t v = 0, cause = 0;
    if (!rv64_vread(cpu, addr, sz, &v, &cause)) {
        uint32_t rem = *rem_p - 1u;
        *rem_p = rem;
        tc_sync(cpu, rem);
        take_trap(cpu, cause, addr, pc);
        if (cpu->status != RV64_STATUS_OK || rem == 0u) return false;
        *igen_p = tc_cur_igen(cpu);
        *npc_out = cpu->pc;
        return true;
    }
    uint32_t rd = ent->rd;
    if (rd) {
        if (is_signed) {
            if (sz == 1u) v = (uint64_t)(int64_t)(int8_t)v;
            else if (sz == 2u) v = (uint64_t)(int64_t)(int16_t)v;
            else if (sz == 4u) v = sext32((uint32_t)v);
        }
        cpu->regs[rd] = v;
    }
    uint32_t rem = *rem_p - 1u;
    *rem_p = rem;
    uint64_t npc = pc + ent->len;
    if (RV64_UNLIKELY(rem == 0u)) {
        cpu->pc = npc;
        tc_sync(cpu, rem);
        return false;
    }
    *npc_out = npc;
    return true;
}

static __attribute__((noinline)) bool tc_store_slow(rv64_state_t *cpu, uint64_t pc, const rv64_dcache_entry_t *ent,
                                                    uint32_t *rem_p, uint32_t *igen_p,
                                                    uint64_t addr, uint32_t sz, uint64_t val, uint64_t *npc_out) {
    uint64_t cause = 0;
    if (!rv64_vwrite(cpu, addr, sz, val, &cause)) {
        uint32_t rem = *rem_p - 1u;
        *rem_p = rem;
        tc_sync(cpu, rem);
        take_trap(cpu, cause, addr, pc);
        if (cpu->status != RV64_STATUS_OK || rem == 0u) return false;
        *igen_p = tc_cur_igen(cpu);
        *npc_out = cpu->pc;
        return true;
    }
    uint32_t rem = *rem_p - 1u;
    *rem_p = rem;
    uint64_t npc = pc + ent->len;
    if (RV64_UNLIKELY(cpu->status != RV64_STATUS_OK || rem == 0u)) {
        cpu->pc = npc;
        tc_sync(cpu, rem);
        return false;
    }
    *npc_out = npc;
    return true;
}

static rv64_status_t tc_slow(TC_ARGS) {
    rem--;
    cpu->pc = pc;
    tc_sync(cpu, rem);
    rv64_exec_slow(cpu, ent, pc);
    cpu->regs[0] = 0;
    if (cpu->status != RV64_STATUS_OK) return cpu->status;
    pc = cpu->pc;
    igen = tc_cur_igen(cpu);
    if (RV64_UNLIKELY((cpu->mip & cpu->mie) != 0u)) {
        if (check_interrupts(cpu)) {
            if (cpu->status != RV64_STATUS_OK) return cpu->status;
            pc = cpu->pc;
            igen = tc_cur_igen(cpu);
        }
    }
    if (RV64_UNLIKELY(rem == 0u)) return cpu->status;
    TC_DISPATCH(pc, rem, igen);
}

static rv64_status_t tc_lui(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_auipc(TC_ARGS) { if (ent->rd) cpu->regs[ent->rd] = ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_jal(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = pc + ent->len; uint64_t npc = ent->imm; TC_NEXT_BR(npc); }
static rv64_status_t tc_jalr(TC_ARGS)  { uint64_t t = (cpu->regs[ent->rs1] + ent->imm) & ~1ull; if (ent->rd) cpu->regs[ent->rd] = pc + ent->len; TC_NEXT_BR(t); }

static rv64_status_t tc_beq(TC_ARGS)   { uint64_t npc = (cpu->regs[ent->rs1] == cpu->regs[ent->rs2]) ? ent->imm : (pc + ent->len); TC_NEXT_BR(npc); }
static rv64_status_t tc_bne(TC_ARGS)   { uint64_t npc = (cpu->regs[ent->rs1] != cpu->regs[ent->rs2]) ? ent->imm : (pc + ent->len); TC_NEXT_BR(npc); }
static rv64_status_t tc_blt(TC_ARGS)   { uint64_t npc = ((int64_t)cpu->regs[ent->rs1] < (int64_t)cpu->regs[ent->rs2]) ? ent->imm : (pc + ent->len); TC_NEXT_BR(npc); }
static rv64_status_t tc_bge(TC_ARGS)   { uint64_t npc = ((int64_t)cpu->regs[ent->rs1] >= (int64_t)cpu->regs[ent->rs2]) ? ent->imm : (pc + ent->len); TC_NEXT_BR(npc); }
static rv64_status_t tc_bltu(TC_ARGS)  { uint64_t npc = (cpu->regs[ent->rs1] < cpu->regs[ent->rs2]) ? ent->imm : (pc + ent->len); TC_NEXT_BR(npc); }
static rv64_status_t tc_bgeu(TC_ARGS)  { uint64_t npc = (cpu->regs[ent->rs1] >= cpu->regs[ent->rs2]) ? ent->imm : (pc + ent->len); TC_NEXT_BR(npc); }

static rv64_status_t tc_addi(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] + ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_slti(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = ((int64_t)cpu->regs[ent->rs1] < (int64_t)ent->imm) ? 1u : 0u; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sltiu(TC_ARGS) { if (ent->rd) cpu->regs[ent->rd] = (cpu->regs[ent->rs1] < ent->imm) ? 1u : 0u; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_xori(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] ^ ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_ori(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] | ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_andi(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] & ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_slli(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] << ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_srli(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] >> ent->imm; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_srai(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = (uint64_t)((int64_t)cpu->regs[ent->rs1] >> ent->imm); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_addiw(TC_ARGS) { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] + (uint32_t)ent->imm); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_slliw(TC_ARGS) { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] << ent->imm); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_srliw(TC_ARGS) { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] >> ent->imm); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sraiw(TC_ARGS) { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)((int32_t)cpu->regs[ent->rs1] >> ent->imm)); uint64_t npc = pc + ent->len; TC_NEXT(npc); }

static rv64_status_t tc_add(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] + cpu->regs[ent->rs2]; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sub(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] - cpu->regs[ent->rs2]; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sll(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] << (cpu->regs[ent->rs2] & 0x3Fu); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_slt(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = ((int64_t)cpu->regs[ent->rs1] < (int64_t)cpu->regs[ent->rs2]) ? 1u : 0u; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sltu(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = (cpu->regs[ent->rs1] < cpu->regs[ent->rs2]) ? 1u : 0u; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_xor(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] ^ cpu->regs[ent->rs2]; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_srl(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] >> (cpu->regs[ent->rs2] & 0x3Fu); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sra(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = (uint64_t)((int64_t)cpu->regs[ent->rs1] >> (cpu->regs[ent->rs2] & 0x3Fu)); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_or(TC_ARGS)    { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] | cpu->regs[ent->rs2]; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_and(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] & cpu->regs[ent->rs2]; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_addw(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] + (uint32_t)cpu->regs[ent->rs2]); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_subw(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] - (uint32_t)cpu->regs[ent->rs2]); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sllw(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] << (cpu->regs[ent->rs2] & 0x1Fu)); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_srlw(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] >> (cpu->regs[ent->rs2] & 0x1Fu)); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_sraw(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)((int32_t)cpu->regs[ent->rs1] >> (cpu->regs[ent->rs2] & 0x1Fu))); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_mul(TC_ARGS)   { if (ent->rd) cpu->regs[ent->rd] = cpu->regs[ent->rs1] * cpu->regs[ent->rs2]; uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_mulw(TC_ARGS)  { if (ent->rd) cpu->regs[ent->rd] = sext32((uint32_t)cpu->regs[ent->rs1] * (uint32_t)cpu->regs[ent->rs2]); uint64_t npc = pc + ent->len; TC_NEXT(npc); }
static rv64_status_t tc_nop(TC_ARGS)   { uint64_t npc = pc + ent->len; TC_NEXT(npc); }

#define TC_LOAD_SLOW_CALL(ADDR, SZ, SIGN) do { \
    uint64_t _npc = 0; \
    if (!tc_load_slow(cpu, pc, ent, &rem, &igen, (ADDR), (SZ), (SIGN), &_npc)) return cpu->status; \
    TC_DISPATCH(_npc, rem, igen); \
} while (0)

static rv64_status_t tc_ld(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = ((addr & 0xFFFull) <= 4088u) ? rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL) : NULL;
    if (RV64_LIKELY(hp != NULL)) {
        uint64_t v; __builtin_memcpy(&v, hp, 8);
        if (ent->rd) cpu->regs[ent->rd] = v;
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 8u, 0u);
}

static rv64_status_t tc_lw(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = ((addr & 0xFFFull) <= 4092u) ? rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL) : NULL;
    if (RV64_LIKELY(hp != NULL)) {
        uint32_t w; __builtin_memcpy(&w, hp, 4);
        if (ent->rd) cpu->regs[ent->rd] = sext32(w);
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 4u, 1u);
}

static rv64_status_t tc_lwu(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = ((addr & 0xFFFull) <= 4092u) ? rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL) : NULL;
    if (RV64_LIKELY(hp != NULL)) {
        uint32_t w; __builtin_memcpy(&w, hp, 4);
        if (ent->rd) cpu->regs[ent->rd] = (uint64_t)w;
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 4u, 0u);
}

static rv64_status_t tc_lh(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = ((addr & 0xFFFull) <= 4094u) ? rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL) : NULL;
    if (RV64_LIKELY(hp != NULL)) {
        uint16_t h; __builtin_memcpy(&h, hp, 2);
        if (ent->rd) cpu->regs[ent->rd] = (uint64_t)(int64_t)(int16_t)h;
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 2u, 1u);
}

static rv64_status_t tc_lhu(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = ((addr & 0xFFFull) <= 4094u) ? rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL) : NULL;
    if (RV64_LIKELY(hp != NULL)) {
        uint16_t h; __builtin_memcpy(&h, hp, 2);
        if (ent->rd) cpu->regs[ent->rd] = (uint64_t)h;
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 2u, 0u);
}

static rv64_status_t tc_lb(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL);
    if (RV64_LIKELY(hp != NULL)) {
        if (ent->rd) cpu->regs[ent->rd] = (uint64_t)(int64_t)(int8_t)hp[0];
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 1u, 1u);
}

static rv64_status_t tc_lbu(TC_ARGS) {
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm;
    uint8_t *hp = rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, NULL);
    if (RV64_LIKELY(hp != NULL)) {
        if (ent->rd) cpu->regs[ent->rd] = (uint64_t)hp[0];
        uint64_t npc = pc + ent->len;
        TC_NEXT(npc);
    }
    TC_LOAD_SLOW_CALL(addr, 1u, 0u);
}

#define TC_STORE_BODY(SZ, TYPE, IN_PAGE) do { \
    uint64_t addr = cpu->regs[ent->rs1] + ent->imm; \
    TYPE val = (TYPE)cpu->regs[ent->rs2]; \
    uint64_t pa_page = 0; \
    uint8_t *hp = (IN_PAGE) ? rv64_tlb_lookup_fast(cpu->w_tlb, cpu->tlb_gen, cpu->d_tlb_perm, addr, &pa_page) : NULL; \
    if (RV64_LIKELY(hp != NULL)) { \
        __builtin_memcpy(hp, &val, (SZ)); \
        if (RV64_UNLIKELY(cpu->reservation_valid)) { \
            uint64_t pa = pa_page + (addr & 0xFFFull); \
            if (pa < cpu->reservation_addr + 8u && pa + (SZ) > cpu->reservation_addr) cpu->reservation_valid = false; \
        } \
        uint64_t npc = pc + ent->len; \
        TC_NEXT(npc); \
    } \
    uint64_t _npc = 0; \
    if (!tc_store_slow(cpu, pc, ent, &rem, &igen, addr, (SZ), (uint64_t)val, &_npc)) return cpu->status; \
    TC_DISPATCH(_npc, rem, igen); \
} while (0)

static rv64_status_t tc_sd(TC_ARGS) { TC_STORE_BODY(8u, uint64_t, (addr & 0xFFFull) <= 4088u); }
static rv64_status_t tc_sw(TC_ARGS) { TC_STORE_BODY(4u, uint32_t, (addr & 0xFFFull) <= 4092u); }
static rv64_status_t tc_sh(TC_ARGS) { TC_STORE_BODY(2u, uint16_t, (addr & 0xFFFull) <= 4094u); }
static rv64_status_t tc_sb(TC_ARGS) { TC_STORE_BODY(1u, uint8_t,  1); }

static const rv64_tc_fn g_tc_tbl[64] = {
    [UOP_SLOW]      = tc_slow,
    [UOP_LUI]       = tc_lui,
    [UOP_AUIPC]     = tc_auipc,
    [UOP_JAL]       = tc_jal,
    [UOP_JALR]      = tc_jalr,
    [UOP_BEQ]       = tc_beq,
    [UOP_BNE]       = tc_bne,
    [UOP_BLT]       = tc_blt,
    [UOP_BGE]       = tc_bge,
    [UOP_BLTU]      = tc_bltu,
    [UOP_BGEU]      = tc_bgeu,
    [UOP_LB]        = tc_lb,
    [UOP_LH]        = tc_lh,
    [UOP_LW]        = tc_lw,
    [UOP_LD]        = tc_ld,
    [UOP_LBU]       = tc_lbu,
    [UOP_LHU]       = tc_lhu,
    [UOP_LWU]       = tc_lwu,
    [UOP_SB]        = tc_sb,
    [UOP_SH]        = tc_sh,
    [UOP_SW]        = tc_sw,
    [UOP_SD]        = tc_sd,
    [UOP_ADDI]      = tc_addi,
    [UOP_SLTI]      = tc_slti,
    [UOP_SLTIU]     = tc_sltiu,
    [UOP_XORI]      = tc_xori,
    [UOP_ORI]       = tc_ori,
    [UOP_ANDI]      = tc_andi,
    [UOP_SLLI]      = tc_slli,
    [UOP_SRLI]      = tc_srli,
    [UOP_SRAI]      = tc_srai,
    [UOP_ADDIW]     = tc_addiw,
    [UOP_SLLIW]     = tc_slliw,
    [UOP_SRLIW]     = tc_srliw,
    [UOP_SRAIW]     = tc_sraiw,
    [UOP_ADD]       = tc_add,
    [UOP_SUB]       = tc_sub,
    [UOP_SLL]       = tc_sll,
    [UOP_SLT]       = tc_slt,
    [UOP_SLTU]      = tc_sltu,
    [UOP_XOR]       = tc_xor,
    [UOP_SRL]       = tc_srl,
    [UOP_SRA]       = tc_sra,
    [UOP_OR]        = tc_or,
    [UOP_AND]       = tc_and,
    [UOP_ADDW]      = tc_addw,
    [UOP_SUBW]      = tc_subw,
    [UOP_SLLW]      = tc_sllw,
    [UOP_SRLW]      = tc_srlw,
    [UOP_SRAW]      = tc_sraw,
    [UOP_MUL]       = tc_mul,
    [UOP_MULW]      = tc_mulw,
    [UOP_FENCE_NOP] = tc_nop,
};

static rv64_status_t rv64_run_tc(rv64_state_t *cpu, uint32_t max_instructions) {
    if (RV64_UNLIKELY(max_instructions == 0u)) return cpu->status;
    uint64_t pc = cpu->pc;
    if (RV64_UNLIKELY((cpu->mip & cpu->mie) != 0u)) {
        if (check_interrupts(cpu)) {
            if (cpu->status != RV64_STATUS_OK) return cpu->status;
            pc = cpu->pc;
        }
    }
    if (RV64_UNLIKELY(cpu->wfi)) {
        cpu->status = RV64_STATUS_WFI;
        return RV64_STATUS_WFI;
    }
    cpu->tc_rem_base = max_instructions;
    uint32_t igen = tc_cur_igen(cpu);
    rv64_dcache_entry_t *ent = cpu->dcache + ((pc >> 1u) & RV64_DCACHE_MASK);
    if (RV64_LIKELY(ent->tag == pc && ent->gen == igen && ent->priv == (uint8_t)cpu->priv)) {
        return g_tc_tbl[ent->op](cpu, pc, ent, max_instructions, igen);
    }
    return tc_miss(cpu, pc, ent, max_instructions, igen);
}
