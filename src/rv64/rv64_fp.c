#include "rv64.h"

/* RISC-V floating-point exception flag bits */
#define FFLAG_NX (1u << 0)
#define FFLAG_UF (1u << 1)
#define FFLAG_OF (1u << 2)
#define FFLAG_DZ (1u << 3)
#define FFLAG_NV (1u << 4)

#define QNAN_F32 0x7FC00000u
#define QNAN_F64 0x7FF8000000000000ull
#define NAN_BOX_MASK 0xFFFFFFFF00000000ull

static inline float bits_to_f32(uint32_t b) {
    union { uint32_t u; float f; } v;
    v.u = b;
    return v.f;
}

static inline uint32_t f32_to_bits(float f) {
    union { uint32_t u; float f; } v;
    v.f = f;
    return v.u;
}

static inline double bits_to_f64(uint64_t b) {
    union { uint64_t u; double d; } v;
    v.u = b;
    return v.d;
}

static inline uint64_t f64_to_bits(double d) {
    union { uint64_t u; double d; } v;
    v.d = d;
    return v.u;
}

static inline uint32_t unbox_f32_bits(uint64_t reg) {
    if ((reg & NAN_BOX_MASK) != NAN_BOX_MASK) {
        return QNAN_F32;
    }
    return (uint32_t)(reg & 0xFFFFFFFFu);
}

static inline void mark_fs_dirty(rv64_state_t *cpu) {
    cpu->mstatus |= RV64_MSTATUS_FS_MASK | RV64_MSTATUS_SD;
}

static inline void write_f32_reg(rv64_state_t *cpu, uint32_t rd, uint32_t bits) {
    cpu->fregs[rd] = NAN_BOX_MASK | (uint64_t)bits;
    mark_fs_dirty(cpu);
}

static inline void write_f64_reg(rv64_state_t *cpu, uint32_t rd, uint64_t bits) {
    cpu->fregs[rd] = bits;
    mark_fs_dirty(cpu);
}

static inline bool is_nan_f32(uint32_t b) {
    return ((b & 0x7F800000u) == 0x7F800000u) && ((b & 0x007FFFFFu) != 0);
}

static inline bool is_snan_f32(uint32_t b) {
    return is_nan_f32(b) && ((b & 0x00400000u) == 0);
}

static inline bool is_nan_f64(uint64_t b) {
    return ((b & 0x7FF0000000000000ull) == 0x7FF0000000000000ull) &&
           ((b & 0x000FFFFFFFFFFFFFull) != 0);
}

static inline bool is_snan_f64(uint64_t b) {
    return is_nan_f64(b) && ((b & 0x0008000000000000ull) == 0);
}

static inline uint32_t canonical_nan_f32(uint32_t b) {
    return is_nan_f32(b) ? QNAN_F32 : b;
}

static inline uint64_t canonical_nan_f64(uint64_t b) {
    return is_nan_f64(b) ? QNAN_F64 : b;
}

static inline int64_t sext64(uint64_t val, int bits) {
    uint32_t sh = (uint32_t)(64 - bits);
    return ((int64_t)(val << sh)) >> sh;
}

/* Freestanding sqrt (native hardware instruction on Wasm and x86-64) */
static inline float rv64_sqrt_f32(float x) {
    return __builtin_sqrtf(x);
}

static inline double rv64_sqrt_f64(double x) {
    return __builtin_sqrt(x);
}

/* Freestanding FMA helpers avoiding external libm symbols on wasm32 -nostdlib */
static inline float rv64_fma_f32(float a, float b, float c) {
    return (float)((double)a * (double)b + (double)c);
}

static inline double rv64_fma_f64(double a, double b, double c) {
#if defined(__wasm__)
    return a * b + c;
#else
    return __builtin_fma(a, b, c);
#endif
}

static uint32_t fclass_f32(uint32_t b) {
    bool sign = (b >> 31) != 0;
    uint32_t exp = (b >> 23) & 0xFFu;
    uint32_t frac = b & 0x7FFFFFu;
    if (exp == 0xFFu) {
        if (frac == 0) return sign ? (1u << 0) : (1u << 7);
        return (frac & 0x00400000u) ? (1u << 9) : (1u << 8);
    }
    if (exp == 0) {
        if (frac == 0) return sign ? (1u << 3) : (1u << 4);
        return sign ? (1u << 2) : (1u << 5);
    }
    return sign ? (1u << 1) : (1u << 6);
}

static uint32_t fclass_f64(uint64_t b) {
    bool sign = (b >> 63) != 0;
    uint32_t exp = (uint32_t)((b >> 52) & 0x7FFu);
    uint64_t frac = b & 0x000FFFFFFFFFFFFFull;
    if (exp == 0x7FFu) {
        if (frac == 0) return sign ? (1u << 0) : (1u << 7);
        return (frac & 0x0008000000000000ull) ? (1u << 9) : (1u << 8);
    }
    if (exp == 0) {
        if (frac == 0) return sign ? (1u << 3) : (1u << 4);
        return sign ? (1u << 2) : (1u << 5);
    }
    return sign ? (1u << 1) : (1u << 6);
}

static uint32_t fp_check_enabled(const rv64_state_t *cpu) {
    return (cpu->mstatus & RV64_MSTATUS_FS_MASK) != 0;
}

bool rv64_exec_fp_load(rv64_state_t *cpu, uint32_t insn, uint64_t pc,
                       uint64_t *cause_out, uint64_t *tval_out, bool *trapped) {
    (void)pc;
    *trapped = false;
    if (!fp_check_enabled(cpu)) {
        return false;
    }
    uint32_t f3 = (insn >> 12) & 7u;
    uint32_t rd = (insn >> 7) & 0x1Fu;
    uint32_t rs1 = (insn >> 15) & 0x1Fu;
    uint64_t addr = cpu->regs[rs1] + (uint64_t)sext64(insn >> 20, 12);

    uint64_t v = 0;
    if (f3 == 2u) { /* FLW */
        if (!rv64_vread(cpu, addr, 4, &v, cause_out)) {
            *tval_out = addr;
            *trapped = true;
            return true;
        }
        write_f32_reg(cpu, rd, (uint32_t)v);
        return true;
    }
    if (f3 == 3u) { /* FLD */
        if (!rv64_vread(cpu, addr, 8, &v, cause_out)) {
            *tval_out = addr;
            *trapped = true;
            return true;
        }
        write_f64_reg(cpu, rd, v);
        return true;
    }
    return false;
}

bool rv64_exec_fp_store(rv64_state_t *cpu, uint32_t insn, uint64_t pc,
                        uint64_t *cause_out, uint64_t *tval_out, bool *trapped) {
    (void)pc;
    *trapped = false;
    if (!fp_check_enabled(cpu)) {
        return false;
    }
    uint32_t f3 = (insn >> 12) & 7u;
    uint32_t rs1 = (insn >> 15) & 0x1Fu;
    uint32_t rs2 = (insn >> 20) & 0x1Fu;
    uint64_t imm = (uint64_t)sext64(((insn >> 25) << 5) | ((insn >> 7) & 0x1Fu), 12);
    uint64_t addr = cpu->regs[rs1] + imm;

    if (f3 == 2u) { /* FSW */
        if (!rv64_vwrite(cpu, addr, 4, cpu->fregs[rs2] & 0xFFFFFFFFull, cause_out)) {
            *tval_out = addr;
            *trapped = true;
            return true;
        }
        return true;
    }
    if (f3 == 3u) { /* FSD */
        if (!rv64_vwrite(cpu, addr, 8, cpu->fregs[rs2], cause_out)) {
            *tval_out = addr;
            *trapped = true;
            return true;
        }
        return true;
    }
    return false;
}

bool rv64_exec_fp_fma(rv64_state_t *cpu, uint32_t insn, uint32_t opcode) {
    if (!fp_check_enabled(cpu)) return false;

    uint32_t fmt = (insn >> 25) & 3u;
    uint32_t rs3 = (insn >> 27) & 0x1Fu;
    uint32_t rs2 = (insn >> 20) & 0x1Fu;
    uint32_t rs1 = (insn >> 15) & 0x1Fu;
    uint32_t rd  = (insn >> 7) & 0x1Fu;

    if (fmt == 0u) { /* single-precision */
        float a = bits_to_f32(unbox_f32_bits(cpu->fregs[rs1]));
        float b = bits_to_f32(unbox_f32_bits(cpu->fregs[rs2]));
        float c = bits_to_f32(unbox_f32_bits(cpu->fregs[rs3]));
        float r = 0.0f;
        switch (opcode) {
        case 0x43u: r = rv64_fma_f32( a, b,  c); break; /* FMADD.S */
        case 0x47u: r = rv64_fma_f32( a, b, -c); break; /* FMSUB.S */
        case 0x4Bu: r = rv64_fma_f32(-a, b,  c); break; /* FNMSUB.S */
        case 0x4Fu: r = rv64_fma_f32(-a, b, -c); break; /* FNMADD.S */
        default: return false;
        }
        write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits(r)));
        return true;
    }
    if (fmt == 1u) { /* double-precision */
        double a = bits_to_f64(cpu->fregs[rs1]);
        double b = bits_to_f64(cpu->fregs[rs2]);
        double c = bits_to_f64(cpu->fregs[rs3]);
        double r = 0.0;
        switch (opcode) {
        case 0x43u: r = rv64_fma_f64( a, b,  c); break; /* FMADD.D */
        case 0x47u: r = rv64_fma_f64( a, b, -c); break; /* FMSUB.D */
        case 0x4Bu: r = rv64_fma_f64(-a, b,  c); break; /* FNMSUB.D */
        case 0x4Fu: r = rv64_fma_f64(-a, b, -c); break; /* FNMADD.D */
        default: return false;
        }
        write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits(r)));
        return true;
    }
    return false;
}

static uint64_t f64_to_int(double d, uint32_t rs2, uint32_t *fflags) {
    bool is_nan = is_nan_f64(f64_to_bits(d));
    switch (rs2) {
    case 0: { /* W (signed 32-bit, sign-extended) */
        if (is_nan || d >= 2147483648.0) { *fflags |= FFLAG_NV; return 0x7FFFFFFFull; }
        if (d < -2147483648.0) { *fflags |= FFLAG_NV; return 0xFFFFFFFF80000000ull; }
        int32_t v = (int32_t)d;
        return (uint64_t)(int64_t)v;
    }
    case 1: { /* WU (unsigned 32-bit, sign-extended) */
        if (is_nan || d >= 4294967296.0) { *fflags |= FFLAG_NV; return 0xFFFFFFFFFFFFFFFFull; }
        if (d < 0.0) { *fflags |= FFLAG_NV; return 0ull; }
        uint32_t v = (uint32_t)d;
        return (uint64_t)(int64_t)(int32_t)v;
    }
    case 2: { /* L (signed 64-bit) */
        if (is_nan || d >= 9223372036854775808.0) { *fflags |= FFLAG_NV; return 0x7FFFFFFFFFFFFFFFull; }
        if (d < -9223372036854775808.0) { *fflags |= FFLAG_NV; return 0x8000000000000000ull; }
        return (uint64_t)(int64_t)d;
    }
    case 3: { /* LU (unsigned 64-bit) */
        if (is_nan || d >= 18446744073709551616.0) { *fflags |= FFLAG_NV; return 0xFFFFFFFFFFFFFFFFull; }
        if (d < 0.0) { *fflags |= FFLAG_NV; return 0ull; }
        return (uint64_t)d;
    }
    default:
        return 0;
    }
}

bool rv64_exec_fp_op(rv64_state_t *cpu, uint32_t insn) {
    if (!fp_check_enabled(cpu)) return false;

    uint32_t f7  = (insn >> 25) & 0x7Fu;
    uint32_t rs2 = (insn >> 20) & 0x1Fu;
    uint32_t rs1 = (insn >> 15) & 0x1Fu;
    uint32_t f3  = (insn >> 12) & 0x7u;
    uint32_t rd  = (insn >> 7) & 0x1Fu;

    uint32_t u1 = unbox_f32_bits(cpu->fregs[rs1]);
    uint32_t u2 = unbox_f32_bits(cpu->fregs[rs2]);
    float f1 = bits_to_f32(u1), f2 = bits_to_f32(u2);

    uint64_t d1b = cpu->fregs[rs1], d2b = cpu->fregs[rs2];
    double d1 = bits_to_f64(d1b), d2 = bits_to_f64(d2b);

    switch (f7) {
    /* --- Single precision arithmetic --- */
    case 0x00u: write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits(f1 + f2))); return true; /* FADD.S */
    case 0x04u: write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits(f1 - f2))); return true; /* FSUB.S */
    case 0x08u: write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits(f1 * f2))); return true; /* FMUL.S */
    case 0x0Cu: /* FDIV.S */
        if (f2 == 0.0f && f1 != 0.0f && !is_nan_f32(u1)) cpu->fcsr |= FFLAG_DZ;
        write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits(f1 / f2)));
        return true;
    case 0x2Cu: /* FSQRT.S */
        if (rs2 != 0) return false;
        write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits(rv64_sqrt_f32(f1))));
        return true;

    /* --- Double precision arithmetic --- */
    case 0x01u: write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits(d1 + d2))); return true; /* FADD.D */
    case 0x05u: write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits(d1 - d2))); return true; /* FSUB.D */
    case 0x09u: write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits(d1 * d2))); return true; /* FMUL.D */
    case 0x0Du: /* FDIV.D */
        if (d2 == 0.0 && d1 != 0.0 && !is_nan_f64(d1b)) cpu->fcsr |= FFLAG_DZ;
        write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits(d1 / d2)));
        return true;
    case 0x2Du: /* FSQRT.D */
        if (rs2 != 0) return false;
        write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits(rv64_sqrt_f64(d1))));
        return true;

    /* --- Sign injection --- */
    case 0x10u: { /* FSGNJ*.S */
        uint32_t s = (f3 == 0) ? (u2 & 0x80000000u) :
                     (f3 == 1) ? ((~u2) & 0x80000000u) :
                     (f3 == 2) ? ((u1 ^ u2) & 0x80000000u) : 0xFFFFFFFFu;
        if (f3 > 2) return false;
        write_f32_reg(cpu, rd, (u1 & 0x7FFFFFFFu) | s);
        return true;
    }
    case 0x11u: { /* FSGNJ*.D */
        uint64_t s = (f3 == 0) ? (d2b & 0x8000000000000000ull) :
                     (f3 == 1) ? ((~d2b) & 0x8000000000000000ull) :
                     (f3 == 2) ? ((d1b ^ d2b) & 0x8000000000000000ull) : 0ull;
        if (f3 > 2) return false;
        write_f64_reg(cpu, rd, (d1b & 0x7FFFFFFFFFFFFFFFull) | s);
        return true;
    }

    /* --- Min / Max --- */
    case 0x14u: { /* FMIN.S / FMAX.S */
        bool n1 = is_nan_f32(u1), n2 = is_nan_f32(u2);
        if (is_snan_f32(u1) || is_snan_f32(u2)) cpu->fcsr |= FFLAG_NV;
        uint32_t r;
        if (n1 && n2) r = QNAN_F32;
        else if (n1) r = u2;
        else if (n2) r = u1;
        else if (u1 == 0x80000000u && u2 == 0x00000000u) r = (f3 == 0) ? u1 : u2;
        else if (u1 == 0x00000000u && u2 == 0x80000000u) r = (f3 == 0) ? u2 : u1;
        else if (f3 == 0) r = (f1 < f2) ? u1 : u2;
        else if (f3 == 1) r = (f1 > f2) ? u1 : u2;
        else return false;
        write_f32_reg(cpu, rd, r);
        return true;
    }
    case 0x15u: { /* FMIN.D / FMAX.D */
        bool n1 = is_nan_f64(d1b), n2 = is_nan_f64(d2b);
        if (is_snan_f64(d1b) || is_snan_f64(d2b)) cpu->fcsr |= FFLAG_NV;
        uint64_t r;
        if (n1 && n2) r = QNAN_F64;
        else if (n1) r = d2b;
        else if (n2) r = d1b;
        else if (d1b == 0x8000000000000000ull && d2b == 0ull) r = (f3 == 0) ? d1b : d2b;
        else if (d1b == 0ull && d2b == 0x8000000000000000ull) r = (f3 == 0) ? d2b : d1b;
        else if (f3 == 0) r = (d1 < d2) ? d1b : d2b;
        else if (f3 == 1) r = (d1 > d2) ? d1b : d2b;
        else return false;
        write_f64_reg(cpu, rd, r);
        return true;
    }

    /* --- Float <-> Double conversions --- */
    case 0x20u: /* FCVT.S.D */
        if (rs2 != 1u) return false;
        write_f32_reg(cpu, rd, canonical_nan_f32(f32_to_bits((float)d1)));
        return true;
    case 0x21u: /* FCVT.D.S */
        if (rs2 != 0u) return false;
        write_f64_reg(cpu, rd, canonical_nan_f64(f64_to_bits((double)f1)));
        return true;

    /* --- Comparisons (write integer rd) --- */
    case 0x50u: { /* FEQ.S / FLT.S / FLE.S */
        bool res = false;
        if (f3 == 2) res = !is_nan_f32(u1) && !is_nan_f32(u2) && (f1 == f2);
        else if (f3 == 1) res = !is_nan_f32(u1) && !is_nan_f32(u2) && (f1 < f2);
        else if (f3 == 0) res = !is_nan_f32(u1) && !is_nan_f32(u2) && (f1 <= f2);
        else return false;
        if (rd != 0) cpu->regs[rd] = res ? 1ull : 0ull;
        return true;
    }
    case 0x51u: { /* FEQ.D / FLT.D / FLE.D */
        bool res = false;
        if (f3 == 2) res = !is_nan_f64(d1b) && !is_nan_f64(d2b) && (d1 == d2);
        else if (f3 == 1) res = !is_nan_f64(d1b) && !is_nan_f64(d2b) && (d1 < d2);
        else if (f3 == 0) res = !is_nan_f64(d1b) && !is_nan_f64(d2b) && (d1 <= d2);
        else return false;
        if (rd != 0) cpu->regs[rd] = res ? 1ull : 0ull;
        return true;
    }

    /* --- Float -> Integer conversions --- */
    case 0x60u: { /* FCVT.{W,WU,L,LU}.S */
        if (rs2 > 3u) return false;
        uint32_t fl = 0;
        uint64_t r = f64_to_int((double)f1, rs2, &fl);
        if (fl) { cpu->fcsr |= fl; mark_fs_dirty(cpu); }
        if (rd != 0) cpu->regs[rd] = r;
        return true;
    }
    case 0x61u: { /* FCVT.{W,WU,L,LU}.D */
        if (rs2 > 3u) return false;
        uint32_t fl = 0;
        uint64_t r = f64_to_int(d1, rs2, &fl);
        if (fl) { cpu->fcsr |= fl; mark_fs_dirty(cpu); }
        if (rd != 0) cpu->regs[rd] = r;
        return true;
    }

    /* --- Integer -> Float conversions --- */
    case 0x68u: { /* FCVT.S.{W,WU,L,LU} */
        uint64_t x = cpu->regs[rs1];
        float r = 0.0f;
        switch (rs2) {
        case 0: r = (float)(int32_t)x; break;
        case 1: r = (float)(uint32_t)x; break;
        case 2: r = (float)(int64_t)x; break;
        case 3: r = (float)x; break;
        default: return false;
        }
        write_f32_reg(cpu, rd, f32_to_bits(r));
        return true;
    }
    case 0x69u: { /* FCVT.D.{W,WU,L,LU} */
        uint64_t x = cpu->regs[rs1];
        double r = 0.0;
        switch (rs2) {
        case 0: r = (double)(int32_t)x; break;
        case 1: r = (double)(uint32_t)x; break;
        case 2: r = (double)(int64_t)x; break;
        case 3: r = (double)x; break;
        default: return false;
        }
        write_f64_reg(cpu, rd, f64_to_bits(r));
        return true;
    }

    /* --- Move FP -> Integer / Classify --- */
    case 0x70u: /* FMV.X.W / FCLASS.S */
        if (rs2 != 0u) return false;
        if (f3 == 0) { if (rd != 0) cpu->regs[rd] = (uint64_t)(int64_t)(int32_t)(cpu->fregs[rs1] & 0xFFFFFFFFu); return true; }
        if (f3 == 1) { if (rd != 0) cpu->regs[rd] = fclass_f32(u1); return true; }
        return false;
    case 0x71u: /* FMV.X.D / FCLASS.D */
        if (rs2 != 0u) return false;
        if (f3 == 0) { if (rd != 0) cpu->regs[rd] = d1b; return true; }
        if (f3 == 1) { if (rd != 0) cpu->regs[rd] = fclass_f64(d1b); return true; }
        return false;

    /* --- Move Integer -> FP --- */
    case 0x78u: /* FMV.W.X */
        if (rs2 != 0u || f3 != 0u) return false;
        write_f32_reg(cpu, rd, (uint32_t)(cpu->regs[rs1] & 0xFFFFFFFFu));
        return true;
    case 0x79u: /* FMV.D.X */
        if (rs2 != 0u || f3 != 0u) return false;
        write_f64_reg(cpu, rd, cpu->regs[rs1]);
        return true;

    default:
        return false;
    }
}
