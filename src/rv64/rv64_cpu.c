#include "rv64.h"

/* RV64GC (IMAFDC + S + U) misa value */
#define RV64_MISA_VALUE ((2ull << 62) | (1ull << 20) | (1ull << 18) | \
                         (1ull << 12) | (1ull << 8)  | (1ull << 5)  | \
                         (1ull << 3)  | (1ull << 2)  | (1ull << 0))

/* Standard CSR numbers */
#define CSR_FFLAGS      0x001u
#define CSR_FRM         0x002u
#define CSR_FCSR        0x003u
#define CSR_SSTATUS     0x100u
#define CSR_SIE         0x104u
#define CSR_STVEC       0x105u
#define CSR_SCOUNTEREN  0x106u
#define CSR_SENVCFG     0x10Au
#define CSR_SSCRATCH    0x140u
#define CSR_SEPC        0x141u
#define CSR_SCAUSE      0x142u
#define CSR_STVAL       0x143u
#define CSR_SIP         0x144u
#define CSR_SATP        0x180u

#define CSR_MSTATUS     0x300u
#define CSR_MISA        0x301u
#define CSR_MEDELEG     0x302u
#define CSR_MIDELEG     0x303u
#define CSR_MIE         0x304u
#define CSR_MTVEC       0x305u
#define CSR_MCOUNTEREN  0x306u
#define CSR_MENVCFG     0x30Au
#define CSR_MSCRATCH    0x340u
#define CSR_MEPC        0x341u
#define CSR_MCAUSE      0x342u
#define CSR_MTVAL       0x343u
#define CSR_MIP         0x344u

#define CSR_MCYCLE      0xB00u
#define CSR_MINSTRET    0xB02u
#define CSR_CYCLE       0xC00u
#define CSR_TIME        0xC01u
#define CSR_INSTRET     0xC02u

#define CSR_MVENDORID   0xF11u
#define CSR_MARCHID     0xF12u
#define CSR_MIMPID      0xF13u
#define CSR_MHARTID     0xF14u

static inline int64_t sext64(uint64_t val, int bits) {
    uint32_t shift = (uint32_t)(64 - bits);
    return ((int64_t)(val << shift)) >> shift;
}

static inline uint64_t sext32(uint32_t val) {
    return (uint64_t)(int64_t)(int32_t)val;
}

static inline uint64_t imm_i(uint32_t insn) { return (uint64_t)sext64(insn >> 20, 12); }
static inline uint64_t imm_s(uint32_t insn) {
    return (uint64_t)sext64(((insn >> 25) << 5) | ((insn >> 7) & 0x1Fu), 12);
}
static inline uint64_t imm_b(uint32_t insn) {
    uint32_t v = (((insn >> 31) & 1u) << 12) | (((insn >> 7) & 1u) << 11) |
                 (((insn >> 25) & 0x3Fu) << 5) | (((insn >> 8) & 0xFu) << 1);
    return (uint64_t)sext64(v, 13);
}
static inline uint64_t imm_u(uint32_t insn) { return sext32(insn & 0xFFFFF000u); }
static inline uint64_t imm_j(uint32_t insn) {
    uint32_t v = (((insn >> 31) & 1u) << 20) | (((insn >> 12) & 0xFFu) << 12) |
                 (((insn >> 20) & 1u) << 11) | (((insn >> 21) & 0x3FFu) << 1);
    return (uint64_t)sext64(v, 21);
}

/* Portable 64x64 -> upper 64 bits unsigned multiplication */
static uint64_t mulhu64(uint64_t a, uint64_t b) {
#if defined(__SIZEOF_INT128__) && !defined(__wasm__)
    return (uint64_t)(((unsigned __int128)a * (unsigned __int128)b) >> 64);
#else
    uint64_t a_lo = a & 0xFFFFFFFFull, a_hi = a >> 32;
    uint64_t b_lo = b & 0xFFFFFFFFull, b_hi = b >> 32;
    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;
#if defined(__wasm__)
    /* Prevent LLVM from folding schoolbook 64x64->128 back into __multi3 under -nostdlib */
    __asm__("" : "+r"(p1));
#endif
    uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFull) + (p2 & 0xFFFFFFFFull);
    return p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
#endif
}

static uint64_t mulh64(int64_t a, int64_t b) {
#if defined(__SIZEOF_INT128__) && !defined(__wasm__)
    return (uint64_t)(((__int128)a * (__int128)b) >> 64);
#else
    uint64_t hi = mulhu64((uint64_t)a, (uint64_t)b);
    if (a < 0) hi -= (uint64_t)b;
    if (b < 0) hi -= (uint64_t)a;
    return hi;
#endif
}

static uint64_t mulhsu64(int64_t a, uint64_t b) {
#if defined(__SIZEOF_INT128__) && !defined(__wasm__)
    return (uint64_t)(((__int128)a * (unsigned __int128)b) >> 64);
#else
    uint64_t hi = mulhu64((uint64_t)a, b);
    if (a < 0) hi -= b;
    return hi;
#endif
}

/* Instruction encoders used by RV64C decompressor */
static inline uint32_t mk_r(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static inline uint32_t mk_i(int32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static inline uint32_t mk_s(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op) {
    uint32_t u = (uint32_t)imm & 0xFFFu;
    return ((u >> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((u & 0x1Fu) << 7) | op;
}
static inline uint32_t mk_b(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) | (rs2 << 20) |
           (rs1 << 15) | (f3 << 12) | (((u >> 1) & 0xFu) << 8) | (((u >> 11) & 1u) << 7) | 0x63u;
}
static inline uint32_t mk_j(int32_t imm, uint32_t rd) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) | (rd << 7) | 0x6Fu;
}

/* Decompress a 16-bit RV64C instruction to its canonical 32-bit form. Returns 0 if illegal. */
static uint32_t rv64_decompress(uint16_t c) {
    uint32_t op = c & 3u;
    uint32_t f3 = (c >> 13) & 7u;
    uint32_t rd = (c >> 7) & 0x1Fu;
    uint32_t rs2 = (c >> 2) & 0x1Fu;
    uint32_t rdp = 8u + ((c >> 2) & 7u);
    uint32_t rs1p = 8u + ((c >> 7) & 7u);

    if (op == 0) {
        switch (f3) {
        case 0: { /* C.ADDI4SPN */
            int32_t imm = (int32_t)((((c >> 5) & 1u) << 3) | (((c >> 6) & 1u) << 2) |
                                    (((c >> 7) & 0xFu) << 6) | (((c >> 11) & 3u) << 4));
            if (imm == 0) return 0;
            return mk_i(imm, 2, 0, rdp, 0x13u);
        }
        case 1: { /* C.FLD */
            int32_t imm = (int32_t)((((c >> 5) & 3u) << 6) | (((c >> 10) & 7u) << 3));
            return mk_i(imm, rs1p, 3, rdp, 0x07u);
        }
        case 2: { /* C.LW */
            int32_t imm = (int32_t)((((c >> 5) & 1u) << 6) | (((c >> 6) & 1u) << 2) |
                                    (((c >> 10) & 7u) << 3));
            return mk_i(imm, rs1p, 2, rdp, 0x03u);
        }
        case 3: { /* C.LD */
            int32_t imm = (int32_t)((((c >> 5) & 3u) << 6) | (((c >> 10) & 7u) << 3));
            return mk_i(imm, rs1p, 3, rdp, 0x03u);
        }
        case 5: { /* C.FSD */
            int32_t imm = (int32_t)((((c >> 5) & 3u) << 6) | (((c >> 10) & 7u) << 3));
            return mk_s(imm, rdp, rs1p, 3, 0x27u);
        }
        case 6: { /* C.SW */
            int32_t imm = (int32_t)((((c >> 5) & 1u) << 6) | (((c >> 6) & 1u) << 2) |
                                    (((c >> 10) & 7u) << 3));
            return mk_s(imm, rdp, rs1p, 2, 0x23u);
        }
        case 7: { /* C.SD */
            int32_t imm = (int32_t)((((c >> 5) & 3u) << 6) | (((c >> 10) & 7u) << 3));
            return mk_s(imm, rdp, rs1p, 3, 0x23u);
        }
        default:
            return 0;
        }
    } else if (op == 1) {
        int32_t imm6 = (int32_t)((((c >> 12) & 1u) << 5) | ((c >> 2) & 0x1Fu));
        if (imm6 & 0x20) imm6 |= ~0x3F;
        switch (f3) {
        case 0: /* C.NOP / C.ADDI */
            return mk_i(imm6, rd, 0, rd, 0x13u);
        case 1: /* C.ADDIW (RV64C) */
            if (rd == 0) return 0;
            return mk_i(imm6, rd, 0, rd, 0x1Bu);
        case 2: /* C.LI */
            return mk_i(imm6, 0, 0, rd, 0x13u);
        case 3:
            if (rd == 2) { /* C.ADDI16SP */
                int32_t imm = (int32_t)((((c >> 2) & 1u) << 5) | (((c >> 3) & 3u) << 7) |
                                        (((c >> 5) & 1u) << 6) | (((c >> 6) & 1u) << 4) |
                                        (((c >> 12) & 1u) << 9));
                if (imm & 0x200) imm |= ~0x3FF;
                if (imm == 0) return 0;
                return mk_i(imm, 2, 0, 2, 0x13u);
            } else { /* C.LUI */
                if (imm6 == 0) return 0;
                return (((uint32_t)imm6 & 0xFFFFFu) << 12) | (rd << 7) | 0x37u;
            }
        case 4: {
            uint32_t f2 = (c >> 10) & 3u;
            uint32_t shamt = (((c >> 12) & 1u) << 5) | ((c >> 2) & 0x1Fu);
            if (f2 == 0) return mk_i((int32_t)shamt, rs1p, 5, rs1p, 0x13u);          /* C.SRLI */
            if (f2 == 1) return mk_i((int32_t)(0x400u | shamt), rs1p, 5, rs1p, 0x13u); /* C.SRAI */
            if (f2 == 2) return mk_i(imm6, rs1p, 7, rs1p, 0x13u);                     /* C.ANDI */
            uint32_t f1 = (c >> 12) & 1u;
            uint32_t f2b = (c >> 5) & 3u;
            if (f1 == 0) {
                if (f2b == 0) return mk_r(0x20u, rdp, rs1p, 0, rs1p, 0x33u); /* C.SUB */
                if (f2b == 1) return mk_r(0x00u, rdp, rs1p, 4, rs1p, 0x33u); /* C.XOR */
                if (f2b == 2) return mk_r(0x00u, rdp, rs1p, 6, rs1p, 0x33u); /* C.OR */
                return mk_r(0x00u, rdp, rs1p, 7, rs1p, 0x33u);               /* C.AND */
            } else {
                if (f2b == 0) return mk_r(0x20u, rdp, rs1p, 0, rs1p, 0x3Bu); /* C.SUBW */
                if (f2b == 1) return mk_r(0x00u, rdp, rs1p, 0, rs1p, 0x3Bu); /* C.ADDW */
                return 0;
            }
        }
        case 5: { /* C.J */
            int32_t imm = (int32_t)((((c >> 2) & 1u) << 5) | (((c >> 3) & 7u) << 1) |
                                    (((c >> 6) & 1u) << 7) | (((c >> 7) & 1u) << 6) |
                                    (((c >> 8) & 1u) << 10) | (((c >> 9) & 3u) << 8) |
                                    (((c >> 11) & 1u) << 4) | (((c >> 12) & 1u) << 11));
            if (imm & 0x800) imm |= ~0xFFF;
            return mk_j(imm, 0);
        }
        case 6:
        case 7: { /* C.BEQZ / C.BNEZ */
            int32_t imm = (int32_t)((((c >> 2) & 1u) << 5) | (((c >> 3) & 3u) << 1) |
                                    (((c >> 5) & 3u) << 6) | (((c >> 10) & 3u) << 3) |
                                    (((c >> 12) & 1u) << 8));
            if (imm & 0x100) imm |= ~0x1FF;
            return mk_b(imm, 0, rs1p, (f3 == 6) ? 0u : 1u);
        }
        }
    } else if (op == 2) {
        switch (f3) {
        case 0: { /* C.SLLI */
            uint32_t shamt = (((c >> 12) & 1u) << 5) | ((c >> 2) & 0x1Fu);
            return mk_i((int32_t)shamt, rd, 1, rd, 0x13u);
        }
        case 1: { /* C.FLDSP */
            int32_t imm = (int32_t)((((c >> 2) & 7u) << 6) | (((c >> 5) & 3u) << 3) |
                                    (((c >> 12) & 1u) << 5));
            return mk_i(imm, 2, 3, rd, 0x07u);
        }
        case 2: { /* C.LWSP */
            if (rd == 0) return 0;
            int32_t imm = (int32_t)((((c >> 2) & 3u) << 6) | (((c >> 4) & 7u) << 2) |
                                    (((c >> 12) & 1u) << 5));
            return mk_i(imm, 2, 2, rd, 0x03u);
        }
        case 3: { /* C.LDSP */
            if (rd == 0) return 0;
            int32_t imm = (int32_t)((((c >> 2) & 7u) << 6) | (((c >> 5) & 3u) << 3) |
                                    (((c >> 12) & 1u) << 5));
            return mk_i(imm, 2, 3, rd, 0x03u);
        }
        case 4:
            if (((c >> 12) & 1u) == 0) {
                if (rs2 == 0) { /* C.JR */
                    if (rd == 0) return 0;
                    return mk_i(0, rd, 0, 0, 0x67u);
                }
                return mk_r(0x00u, rs2, 0, 0, rd, 0x33u); /* C.MV */
            } else {
                if (rs2 == 0) {
                    if (rd == 0) return 0x00100073u;       /* C.EBREAK */
                    return mk_i(0, rd, 0, 1, 0x67u);       /* C.JALR */
                }
                return mk_r(0x00u, rs2, rd, 0, rd, 0x33u); /* C.ADD */
            }
        case 5: { /* C.FSDSP */
            int32_t imm = (int32_t)((((c >> 7) & 7u) << 6) | (((c >> 10) & 7u) << 3));
            return mk_s(imm, rs2, 2, 3, 0x27u);
        }
        case 6: { /* C.SWSP */
            int32_t imm = (int32_t)((((c >> 7) & 3u) << 6) | (((c >> 9) & 0xFu) << 2));
            return mk_s(imm, rs2, 2, 2, 0x23u);
        }
        case 7: { /* C.SDSP */
            int32_t imm = (int32_t)((((c >> 7) & 7u) << 6) | (((c >> 10) & 7u) << 3));
            return mk_s(imm, rs2, 2, 3, 0x23u);
        }
        default:
            return 0;
        }
    }
    return 0;
}

static bool csr_read(const rv64_state_t *cpu, uint32_t csr, uint64_t *out) {
    if (csr >= 0x3A0u && csr <= 0x3AFu) { *out = 0; return true; }
    if (csr >= 0x3B0u && csr <= 0x3EFu) { *out = 0; return true; }

    switch (csr) {
    case CSR_FFLAGS:     *out = cpu->fcsr & 0x1Fu; return true;
    case CSR_FRM:        *out = (cpu->fcsr >> 5) & 0x7u; return true;
    case CSR_FCSR:       *out = cpu->fcsr & 0xFFu; return true;
    case CSR_MSTATUS:    *out = cpu->mstatus; return true;
    case CSR_MISA:       *out = RV64_MISA_VALUE; return true;
    case CSR_MEDELEG:    *out = cpu->medeleg; return true;
    case CSR_MIDELEG:    *out = cpu->mideleg; return true;
    case CSR_MIE:        *out = cpu->mie; return true;
    case CSR_MTVEC:      *out = cpu->mtvec; return true;
    case CSR_MCOUNTEREN: *out = cpu->mcounteren; return true;
    case CSR_MENVCFG:    *out = cpu->menvcfg; return true;
    case CSR_MSCRATCH:   *out = cpu->mscratch; return true;
    case CSR_MEPC:       *out = cpu->mepc; return true;
    case CSR_MCAUSE:     *out = cpu->mcause; return true;
    case CSR_MTVAL:      *out = cpu->mtval; return true;
    case CSR_MIP:        *out = cpu->mip; return true;

    case CSR_SSTATUS:    *out = cpu->mstatus & RV64_SSTATUS_MASK; return true;
    case CSR_SIE:        *out = cpu->mie & cpu->mideleg; return true;
    case CSR_STVEC:      *out = cpu->stvec; return true;
    case CSR_SCOUNTEREN: *out = cpu->scounteren; return true;
    case CSR_SENVCFG:    *out = cpu->senvcfg; return true;
    case CSR_SSCRATCH:   *out = cpu->sscratch; return true;
    case CSR_SEPC:       *out = cpu->sepc; return true;
    case CSR_SCAUSE:     *out = cpu->scause; return true;
    case CSR_STVAL:      *out = cpu->stval; return true;
    case CSR_SIP:        *out = cpu->mip & cpu->mideleg; return true;
    case CSR_SATP:       *out = cpu->satp; return true;

    case CSR_MCYCLE:
    case CSR_CYCLE:      *out = cpu->cycle; return true;
    case CSR_TIME:       *out = cpu->mtime; return true;
    case CSR_MINSTRET:
    case CSR_INSTRET:    *out = cpu->instret; return true;

    case CSR_MVENDORID:  *out = 0xFF0FF0FFull; return true;
    case CSR_MARCHID:    *out = 0; return true;
    case CSR_MIMPID:     *out = 1; return true;
    case CSR_MHARTID:    *out = 0; return true;
    default:
        return false;
    }
}

static bool csr_write(rv64_state_t *cpu, uint32_t csr, uint64_t val) {
    if (csr >= 0x3A0u && csr <= 0x3EFu) { return true; }

    switch (csr) {
    case CSR_FFLAGS:
        cpu->fcsr = (cpu->fcsr & ~0x1Fu) | (uint32_t)(val & 0x1Fu);
        cpu->mstatus |= RV64_MSTATUS_FS_MASK | RV64_MSTATUS_SD;
        return true;
    case CSR_FRM:
        cpu->fcsr = (cpu->fcsr & ~0xE0u) | (uint32_t)((val & 0x7u) << 5);
        cpu->mstatus |= RV64_MSTATUS_FS_MASK | RV64_MSTATUS_SD;
        return true;
    case CSR_FCSR:
        cpu->fcsr = (uint32_t)(val & 0xFFu);
        cpu->mstatus |= RV64_MSTATUS_FS_MASK | RV64_MSTATUS_SD;
        return true;
    case CSR_MSTATUS: {
        uint64_t old = cpu->mstatus;
        cpu->mstatus = (val & ~(RV64_MSTATUS_UXL_MASK | RV64_MSTATUS_SXL_MASK | RV64_MSTATUS_SD)) |
                       (2ull << 32) | (2ull << 34);
        if ((cpu->mstatus & RV64_MSTATUS_FS_MASK) == RV64_MSTATUS_FS_MASK) {
            cpu->mstatus |= RV64_MSTATUS_SD;
        }
        if ((old ^ cpu->mstatus) & (RV64_MSTATUS_MPRV | RV64_MSTATUS_MPP_MASK |
                                    RV64_MSTATUS_SUM | RV64_MSTATUS_MXR)) {
            rv64_update_mmu_perm(cpu);
        }
        return true;
    }
    case CSR_MISA:       return true;
    case CSR_MEDELEG:    cpu->medeleg = val; return true;
    case CSR_MIDELEG:    cpu->mideleg = val; return true;
    case CSR_MIE:        cpu->mie = val; return true;
    case CSR_MTVEC:      cpu->mtvec = val; return true;
    case CSR_MCOUNTEREN: cpu->mcounteren = val; return true;
    case CSR_MENVCFG:    cpu->menvcfg = val; return true;
    case CSR_MSCRATCH:   cpu->mscratch = val; return true;
    case CSR_MEPC:       cpu->mepc = val & ~1ull; return true;
    case CSR_MCAUSE:     cpu->mcause = val; return true;
    case CSR_MTVAL:      cpu->mtval = val; return true;
    case CSR_MIP: {
        uint64_t mask = RV64_MIP_SSIP | RV64_MIP_STIP | RV64_MIP_SEIP;
        cpu->mip = (cpu->mip & ~mask) | (val & mask);
        return true;
    }

    case CSR_SSTATUS: {
        uint64_t old = cpu->mstatus;
        uint64_t wr_mask = RV64_SSTATUS_MASK & ~(RV64_MSTATUS_UXL_MASK | RV64_MSTATUS_SD);
        cpu->mstatus = ((cpu->mstatus & ~wr_mask) | (val & wr_mask)) & ~RV64_MSTATUS_SD;
        if ((cpu->mstatus & RV64_MSTATUS_FS_MASK) == RV64_MSTATUS_FS_MASK) {
            cpu->mstatus |= RV64_MSTATUS_SD;
        }
        if ((old ^ cpu->mstatus) & (RV64_MSTATUS_SUM | RV64_MSTATUS_MXR)) {
            rv64_update_mmu_perm(cpu);
        }
        return true;
    }
    case CSR_SIE: {
        uint64_t mask = cpu->mideleg;
        cpu->mie = (cpu->mie & ~mask) | (val & mask);
        return true;
    }
    case CSR_STVEC:      cpu->stvec = val; return true;
    case CSR_SCOUNTEREN: cpu->scounteren = val; return true;
    case CSR_SENVCFG:    cpu->senvcfg = val; return true;
    case CSR_SSCRATCH:   cpu->sscratch = val; return true;
    case CSR_SEPC:       cpu->sepc = val & ~1ull; return true;
    case CSR_SCAUSE:     cpu->scause = val; return true;
    case CSR_STVAL:      cpu->stval = val; return true;
    case CSR_SIP: {
        uint64_t mask = cpu->mideleg & RV64_MIP_SSIP;
        cpu->mip = (cpu->mip & ~mask) | (val & mask);
        return true;
    }
    case CSR_SATP: {
        uint64_t mode = val >> 60;
        if (mode != 0ull && mode != 8ull) {
            /* WARL: only Bare (0) and Sv39 (8) are implemented; ignore Sv48/Sv57 probes */
            return true;
        }
        if (cpu->satp != val) {
#ifdef RV64_PROFILE
            cpu->prof.tlb_flush_all_satp++;
#endif
            cpu->satp = val;
            rv64_update_mmu_perm(cpu);
            rv64_tlb_flush_satp(cpu);
        }
        return true;
    }
    case CSR_MCYCLE:     cpu->cycle = val; return true;
    case CSR_MINSTRET:   cpu->instret = val; return true;
    default:
        return false;
    }
}

static void take_trap(rv64_state_t *cpu, uint64_t cause, uint64_t tval, uint64_t epc) {
    bool is_irq = (cause & RV64_CAUSE_IRQ_BIT) != 0;
    uint32_t code = (uint32_t)(cause & 0x3Fu);

#ifdef RV64_PROFILE
    cpu->prof.trap_count++;
    if (is_irq) cpu->prof.irq_count++;
#endif

    cpu->wfi = false;

    bool deleg = false;
    if (cpu->priv <= RV64_PRIV_S) {
        if (is_irq) {
            deleg = ((cpu->mideleg >> code) & 1ull) != 0;
        } else {
            deleg = ((cpu->medeleg >> code) & 1ull) != 0;
        }
    }

    if (deleg) {
        cpu->sepc = epc;
        cpu->scause = cause;
        cpu->stval = tval;

        uint64_t ms = cpu->mstatus;
        bool sie = (ms & RV64_MSTATUS_SIE) != 0;
        ms &= ~(RV64_MSTATUS_SIE | RV64_MSTATUS_SPIE | RV64_MSTATUS_SPP);
        if (sie) ms |= RV64_MSTATUS_SPIE;
        if (cpu->priv == RV64_PRIV_S) ms |= RV64_MSTATUS_SPP;
        cpu->mstatus = ms;
        cpu->priv = RV64_PRIV_S;
        rv64_update_mmu_perm(cpu);

        uint64_t base = cpu->stvec & ~3ull;
        if (base == 0) {
            cpu->status = RV64_STATUS_FAULT;
            cpu->fault_pc = epc;
            cpu->fault_cause = cause;
            cpu->fault_tval = tval;
            cpu->pc = epc;
            return;
        }
        cpu->pc = (is_irq && (cpu->stvec & 3ull) == 1ull) ? (base + code * 4ull) : base;
    } else {
        cpu->mepc = epc;
        cpu->mcause = cause;
        cpu->mtval = tval;

        uint64_t ms = cpu->mstatus;
        bool mie = (ms & RV64_MSTATUS_MIE) != 0;
        ms &= ~(RV64_MSTATUS_MIE | RV64_MSTATUS_MPIE | RV64_MSTATUS_MPP_MASK);
        if (mie) ms |= RV64_MSTATUS_MPIE;
        ms |= ((uint64_t)(cpu->priv & 3u)) << RV64_MSTATUS_MPP_SHFT;
        cpu->mstatus = ms;
        cpu->priv = RV64_PRIV_M;
        rv64_update_mmu_perm(cpu);

        uint64_t base = cpu->mtvec & ~3ull;
        if (base == 0) {
            cpu->status = RV64_STATUS_FAULT;
            cpu->fault_pc = epc;
            cpu->fault_cause = cause;
            cpu->fault_tval = tval;
            cpu->pc = epc;
            return;
        }
        cpu->pc = (is_irq && (cpu->mtvec & 3ull) == 1ull) ? (base + code * 4ull) : base;
    }
}

static bool check_interrupts(rv64_state_t *cpu) {
    uint64_t pending = cpu->mip & cpu->mie;
    if (!pending) return false;
    cpu->wfi = false;

    /* Machine-mode interrupts (not delegated) */
    uint64_t m_pending = pending & ~cpu->mideleg;
    bool m_enabled = (cpu->priv < RV64_PRIV_M) ||
                     (cpu->priv == RV64_PRIV_M && (cpu->mstatus & RV64_MSTATUS_MIE));
    if (m_pending && m_enabled) {
        uint32_t code = (m_pending & RV64_MIP_MEIP) ? RV64_CAUSE_MEI :
                        (m_pending & RV64_MIP_MSIP) ? RV64_CAUSE_MSI :
                        (m_pending & RV64_MIP_MTIP) ? RV64_CAUSE_MTI : 0u;
        if (code != 0) {
            take_trap(cpu, RV64_CAUSE_IRQ_BIT | code, 0, cpu->pc);
            return true;
        }
    }

    /* Supervisor-mode delegated interrupts */
    uint64_t s_pending = pending & cpu->mideleg;
    bool s_enabled = (cpu->priv < RV64_PRIV_S) ||
                     (cpu->priv == RV64_PRIV_S && (cpu->mstatus & RV64_MSTATUS_SIE));
    if (s_pending && s_enabled) {
        uint32_t code = (s_pending & RV64_MIP_SEIP) ? RV64_CAUSE_SEI :
                        (s_pending & RV64_MIP_SSIP) ? RV64_CAUSE_SSI :
                        (s_pending & RV64_MIP_STIP) ? RV64_CAUSE_STI : 0u;
        if (code != 0) {
            take_trap(cpu, RV64_CAUSE_IRQ_BIT | code, 0, cpu->pc);
            return true;
        }
    }
    return false;
}

void rv64_init(rv64_state_t *cpu, uint8_t *ram, uint64_t ram_size, uint64_t ram_base) {
    rv64_memzero(cpu, sizeof(*cpu));
    cpu->ram = ram;
    cpu->ram_size = ram_size;
    cpu->ram_base = ram_base;
    rv64_reset(cpu, ram_base, 0, true);
}

void rv64_reset(rv64_state_t *cpu, uint64_t start_pc, uint64_t dtb_addr, bool use_builtin_sbi) {
    uint8_t *ram = cpu->ram;
    uint64_t ram_size = cpu->ram_size;
    uint64_t ram_base = cpu->ram_base;
    rv64_uart_tx_cb cb = cpu->uart.tx_cb;
    void *ud = cpu->uart.tx_userdata;
    rv64_dcache_entry_t *dcache = cpu->dcache;
    bool blk_attached[RV64_MAX_VIRTIO_BLK];
    rv64_blk_backend_t blk_backend[RV64_MAX_VIRTIO_BLK];
    for (uint32_t i = 0; i < RV64_MAX_VIRTIO_BLK; ++i) {
        blk_attached[i] = cpu->blk[i].attached;
        blk_backend[i] = cpu->blk[i].backend;
    }
    bool net_attached = cpu->net.attached;
    uint8_t net_mac[6];
    rv64_memcpy(net_mac, cpu->net.mac, 6);
    rv64_net_tx_cb net_cb = cpu->net.tx_cb;
    void *net_ud = cpu->net.tx_userdata;
    bool input_attached[RV64_MAX_VIRTIO_INPUT];
    bool input_tablet[RV64_MAX_VIRTIO_INPUT];
    for (uint32_t i = 0; i < RV64_MAX_VIRTIO_INPUT; ++i) {
        input_attached[i] = cpu->input[i].attached;
        input_tablet[i] = cpu->input[i].is_tablet;
    }
    bool gpu_attached = cpu->gpu.attached;
    rv64_gpu_backing_t *gpu_pool = cpu->gpu.backing_pool;
    uint32_t gpu_cap = cpu->gpu.backing_cap;
    uint8_t *gpu_cursor = cpu->gpu.cursor_rgba;
    uint8_t *fb = cpu->fb;
    uint64_t fb_size = cpu->fb_size;
    uint32_t fb_w = cpu->fb_width;
    uint32_t fb_h = cpu->fb_height;
    bool rtc_enabled = cpu->rtc.enabled;
    uint64_t rtc_base_ns = cpu->rtc.base_ns;
    bool jit_enabled = cpu->jit_enabled;

    rv64_memzero(cpu, sizeof(*cpu));
    cpu->ram = ram;
    cpu->ram_size = ram_size;
    cpu->ram_base = ram_base;
    cpu->uart.tx_cb = cb;
    cpu->uart.tx_userdata = ud;
    cpu->dcache = dcache;
    cpu->tlb_gen = 1u;
    cpu->icache_gen = 1u;
    cpu->u_icache_gen = 1u;
    cpu->jit_k_gen = 1u;
    if (dcache) {
        for (uint32_t i = 0; i < RV64_DCACHE_SIZE; ++i) dcache[i].gen = 0;
    }
    for (uint32_t i = 0; i < RV64_MAX_VIRTIO_BLK; ++i) {
        cpu->blk[i].attached = blk_attached[i];
        cpu->blk[i].backend = blk_backend[i];
    }
    cpu->net.attached = net_attached;
    rv64_memcpy(cpu->net.mac, net_mac, 6);
    cpu->net.tx_cb = net_cb;
    cpu->net.tx_userdata = net_ud;
    for (uint32_t i = 0; i < RV64_MAX_VIRTIO_INPUT; ++i) {
        cpu->input[i].attached = input_attached[i];
        cpu->input[i].is_tablet = input_tablet[i];
    }
    cpu->gpu.attached = gpu_attached;
    cpu->gpu.backing_pool = gpu_pool;
    cpu->gpu.backing_cap = gpu_cap;
    cpu->gpu.cursor_rgba = gpu_cursor;
    cpu->fb = fb;
    cpu->fb_size = fb_size;
    cpu->fb_width = fb_w;
    cpu->fb_height = fb_h;
    cpu->rtc.enabled = rtc_enabled;
    cpu->rtc.base_ns = rtc_base_ns;
    cpu->jit_enabled = jit_enabled;
    if (fb && fb_size > 0) {
        rv64_memzero(fb, (size_t)fb_size);
        cpu->fb_dirty = true;
    }

    rv64_plic_reset(cpu);
    rv64_uart_reset(cpu);
    rv64_rtc_reset(cpu);
    rv64_virtio_blk_reset_all(cpu);
    rv64_virtio_net_reset(cpu);
    rv64_virtio_input_reset_all(cpu);
    rv64_virtio_gpu_reset(cpu);
    rv64_tlb_flush_all(cpu);

    cpu->pc = start_pc;
    cpu->regs[10] = 0;        /* a0 = hartid 0 */
    cpu->regs[11] = dtb_addr; /* a1 = DTB physical address */
    /* UXL=64, SXL=64, FS=Initial (1) so FP context is available */
    cpu->mstatus = (2ull << 32) | (2ull << 34) | (1ull << RV64_MSTATUS_FS_SHFT);
    cpu->use_builtin_sbi = use_builtin_sbi;

    if (use_builtin_sbi) {
        cpu->priv = RV64_PRIV_S;
        cpu->mideleg = RV64_MIP_SSIP | RV64_MIP_STIP | RV64_MIP_SEIP;
        /* Delegate misaligned, access, illegal instr (lazy FPU/SIGILL), breakpoint, U-ecall, page faults */
        cpu->medeleg = 0x0000B1FFull;
    } else {
        cpu->priv = RV64_PRIV_M;
        cpu->mstatus |= (3ull << RV64_MSTATUS_MPP_SHFT);
    }
    rv64_update_mmu_perm(cpu);
    cpu->status = RV64_STATUS_OK;
}

void rv64_set_uart_tx_callback(rv64_state_t *cpu, rv64_uart_tx_cb cb, void *userdata) {
    cpu->uart.tx_cb = cb;
    cpu->uart.tx_userdata = userdata;
}

void rv64_attach_dcache(rv64_state_t *cpu, rv64_dcache_entry_t *buf) {
    cpu->dcache = buf;
    cpu->last_ipage_gen = 0;
    if (buf) {
        for (uint32_t i = 0; i < RV64_DCACHE_SIZE; ++i) buf[i].gen = 0;
    }
}

void rv64_attach_fb(rv64_state_t *cpu, uint8_t *fb, uint64_t size, uint32_t width, uint32_t height) {
    cpu->fb = fb;
    cpu->fb_size = fb ? size : 0;
    cpu->fb_width = fb ? width : 0;
    cpu->fb_height = fb ? height : 0;
    cpu->fb_dirty = false;
    if (fb && size > 0) {
        rv64_memzero(fb, (size_t)size);
    }
}

void rv64_icache_flush(rv64_state_t *cpu) {
#ifdef RV64_PROFILE
    cpu->prof.icache_flush_fencei++;
#endif
    cpu->icache_gen++;
    cpu->u_icache_gen++;
    cpu->jit_k_gen++;
    if (cpu->jit_k_gen == 0u) cpu->jit_k_gen = 1u;
    cpu->jit_flush_vaddr_seq += 2u; /* FENCE.I: JS verifies rawBytes before reusing blocks */
    cpu->last_ipage_gen = 0;
    if (RV64_UNLIKELY(cpu->icache_gen == 0u || cpu->u_icache_gen == 0u)) {
        cpu->icache_gen = 1u;
        cpu->u_icache_gen = 1u;
        if (cpu->dcache) {
            for (uint32_t i = 0; i < RV64_DCACHE_SIZE; ++i) cpu->dcache[i].gen = 0;
        }
    }
}

void rv64_attach_blk_slot(rv64_state_t *cpu, uint32_t slot, const rv64_blk_backend_t *backend) {
    if (slot >= RV64_MAX_VIRTIO_BLK) return;
    if (backend) {
        cpu->blk[slot].attached = true;
        cpu->blk[slot].backend = *backend;
    } else {
        cpu->blk[slot].attached = false;
    }
}

void rv64_attach_blk(rv64_state_t *cpu, const rv64_blk_backend_t *backend) {
    rv64_attach_blk_slot(cpu, 0, backend);
}

bool rv64_uart_push_rx(rv64_state_t *cpu, uint8_t ch) {
    rv64_uart_t *u = &cpu->uart;
    uint32_t next = (u->rx_head + 1u) & (RV64_UART_RX_CAP - 1u);
    if (next == u->rx_tail) return false;
    u->rx_buf[u->rx_head] = ch;
    u->rx_head = next;
    cpu->wfi = false;
    rv64_uart_update_irq(cpu);
    return true;
}

uint32_t rv64_uart_pop_tx(rv64_state_t *cpu, uint8_t *out, uint32_t max_len) {
    rv64_uart_t *u = &cpu->uart;
    uint32_t n = 0;
    while (n < max_len && u->tx_tail != u->tx_head) {
        out[n++] = u->tx_buf[u->tx_tail];
        u->tx_tail = (u->tx_tail + 1u) & (RV64_UART_TX_CAP - 1u);
    }
    return n;
}

void rv64_advance_timer(rv64_state_t *cpu, uint64_t elapsed_ticks) {
    cpu->mtime += elapsed_ticks;
    if (cpu->timer_enabled && cpu->mtime >= cpu->mtimecmp) {
        cpu->mip |= RV64_MIP_MTIP;
        cpu->wfi = false;
    }
    if (cpu->use_builtin_sbi && cpu->sbi_timer_enabled && cpu->mtime >= cpu->sbi_mtimecmp) {
        cpu->mip |= RV64_MIP_STIP;
        cpu->wfi = false;
    }
    if (cpu->rtc.enabled && cpu->rtc.alarm_armed) {
        rv64_rtc_update_irq(cpu);
    }
}

bool rv64_load_bytes(rv64_state_t *cpu, uint64_t addr, const uint8_t *data, uint64_t len) {
    uint8_t *dst = rv64_ram_ptr(cpu, addr, len);
    if (!dst) return false;
    rv64_memcpy(dst, data, (size_t)len);
    return true;
}

static bool exec_m64(uint32_t f3, uint64_t a, uint64_t b, uint64_t *res) {
    int64_t sa = (int64_t)a, sb = (int64_t)b;
    switch (f3) {
    case 0: *res = a * b; return true;
    case 1: *res = mulh64(sa, sb); return true;
    case 2: *res = mulhsu64(sa, b); return true;
    case 3: *res = mulhu64(a, b); return true;
    case 4:
        if (b == 0) *res = ~0ull;
        else if (sa == INT64_MIN && sb == -1) *res = (uint64_t)INT64_MIN;
        else *res = (uint64_t)(sa / sb);
        return true;
    case 5: *res = (b == 0) ? ~0ull : (a / b); return true;
    case 6:
        if (b == 0) *res = a;
        else if (sa == INT64_MIN && sb == -1) *res = 0;
        else *res = (uint64_t)(sa % sb);
        return true;
    case 7: *res = (b == 0) ? a : (a % b); return true;
    default: return false;
    }
}

static bool exec_m32(uint32_t f3, uint32_t a, uint32_t b, uint64_t *res) {
    int32_t sa = (int32_t)a, sb = (int32_t)b;
    switch (f3) {
    case 0: *res = sext32(a * b); return true;
    case 4:
        if (b == 0) *res = ~0ull;
        else if (sa == INT32_MIN && sb == -1) *res = sext32(0x80000000u);
        else *res = sext32((uint32_t)(sa / sb));
        return true;
    case 5: *res = (b == 0) ? ~0ull : sext32(a / b); return true;
    case 6:
        if (b == 0) *res = sext32(a);
        else if (sa == INT32_MIN && sb == -1) *res = 0;
        else *res = sext32((uint32_t)(sa % sb));
        return true;
    case 7: *res = (b == 0) ? sext32(a) : sext32(a % b); return true;
    default: return false;
    }
}

/* Compact pre-decoded micro-ops for the RV64GC hot execution loop */
enum {
    UOP_SLOW = 0,
    UOP_LUI, UOP_AUIPC,
    UOP_JAL, UOP_JALR,
    UOP_BEQ, UOP_BNE, UOP_BLT, UOP_BGE, UOP_BLTU, UOP_BGEU,
    UOP_LB, UOP_LH, UOP_LW, UOP_LD, UOP_LBU, UOP_LHU, UOP_LWU,
    UOP_SB, UOP_SH, UOP_SW, UOP_SD,
    UOP_ADDI, UOP_SLTI, UOP_SLTIU, UOP_XORI, UOP_ORI, UOP_ANDI,
    UOP_SLLI, UOP_SRLI, UOP_SRAI,
    UOP_ADDIW, UOP_SLLIW, UOP_SRLIW, UOP_SRAIW,
    UOP_ADD, UOP_SUB, UOP_SLL, UOP_SLT, UOP_SLTU, UOP_XOR, UOP_SRL, UOP_SRA, UOP_OR, UOP_AND,
    UOP_ADDW, UOP_SUBW, UOP_SLLW, UOP_SRLW, UOP_SRAW,
    UOP_MUL, UOP_MULW,
    UOP_FENCE_NOP
};

static inline void rv64_decode_uop(rv64_dcache_entry_t *ent, uint64_t pc, uint32_t insn,
                                   uint32_t raw, uint8_t len, uint32_t gen, uint8_t priv) {
    uint32_t opcode = insn & 0x7Fu;
    uint32_t rd     = (insn >> 7) & 0x1Fu;
    uint32_t f3     = (insn >> 12) & 0x7u;
    uint32_t rs1    = (insn >> 15) & 0x1Fu;
    uint32_t rs2    = (insn >> 20) & 0x1Fu;
    uint32_t f7     = (insn >> 25) & 0x7Fu;

    uint8_t op = UOP_SLOW;
    uint64_t imm = 0;

    switch (opcode) {
    case 0x37u: op = UOP_LUI; imm = imm_u(insn); break;
    case 0x17u: op = UOP_AUIPC; imm = pc + imm_u(insn); break;
    case 0x6Fu: {
        uint64_t target = pc + imm_j(insn);
        if ((target & 1ull) == 0) { op = UOP_JAL; imm = target; }
        break;
    }
    case 0x67u:
        if (f3 == 0) { op = UOP_JALR; imm = imm_i(insn); }
        break;
    case 0x63u: {
        uint64_t target = pc + imm_b(insn);
        if ((target & 1ull) == 0) {
            imm = target;
            switch (f3) {
            case 0: op = UOP_BEQ; break;
            case 1: op = UOP_BNE; break;
            case 4: op = UOP_BLT; break;
            case 5: op = UOP_BGE; break;
            case 6: op = UOP_BLTU; break;
            case 7: op = UOP_BGEU; break;
            default: break;
            }
        }
        break;
    }
    case 0x03u:
        imm = imm_i(insn);
        switch (f3) {
        case 0: op = UOP_LB; break;
        case 1: op = UOP_LH; break;
        case 2: op = UOP_LW; break;
        case 3: op = UOP_LD; break;
        case 4: op = UOP_LBU; break;
        case 5: op = UOP_LHU; break;
        case 6: op = UOP_LWU; break;
        default: break;
        }
        break;
    case 0x23u:
        imm = imm_s(insn);
        switch (f3) {
        case 0: op = UOP_SB; break;
        case 1: op = UOP_SH; break;
        case 2: op = UOP_SW; break;
        case 3: op = UOP_SD; break;
        default: break;
        }
        break;
    case 0x13u:
        switch (f3) {
        case 0: op = UOP_ADDI;  imm = imm_i(insn); break;
        case 2: op = UOP_SLTI;  imm = imm_i(insn); break;
        case 3: op = UOP_SLTIU; imm = imm_i(insn); break;
        case 4: op = UOP_XORI;  imm = imm_i(insn); break;
        case 6: op = UOP_ORI;   imm = imm_i(insn); break;
        case 7: op = UOP_ANDI;  imm = imm_i(insn); break;
        case 1: op = UOP_SLLI;  imm = (insn >> 20) & 0x3Fu; break;
        case 5:
            op = ((insn >> 30) & 1u) ? UOP_SRAI : UOP_SRLI;
            imm = (insn >> 20) & 0x3Fu;
            break;
        }
        break;
    case 0x1Bu:
        switch (f3) {
        case 0: op = UOP_ADDIW; imm = imm_i(insn); break;
        case 1: op = UOP_SLLIW; imm = (insn >> 20) & 0x1Fu; break;
        case 5:
            op = ((insn >> 30) & 1u) ? UOP_SRAIW : UOP_SRLIW;
            imm = (insn >> 20) & 0x1Fu;
            break;
        default: break;
        }
        break;
    case 0x33u:
        if (f7 == 0u) {
            switch (f3) {
            case 0: op = UOP_ADD; break;
            case 1: op = UOP_SLL; break;
            case 2: op = UOP_SLT; break;
            case 3: op = UOP_SLTU; break;
            case 4: op = UOP_XOR; break;
            case 5: op = UOP_SRL; break;
            case 6: op = UOP_OR; break;
            case 7: op = UOP_AND; break;
            }
        } else if (f7 == 0x20u) {
            if (f3 == 0) op = UOP_SUB;
            else if (f3 == 5) op = UOP_SRA;
        } else if (f7 == 1u && f3 == 0u) {
            op = UOP_MUL;
        }
        break;
    case 0x3Bu:
        if (f7 == 0u) {
            switch (f3) {
            case 0: op = UOP_ADDW; break;
            case 1: op = UOP_SLLW; break;
            case 5: op = UOP_SRLW; break;
            default: break;
            }
        } else if (f7 == 0x20u) {
            if (f3 == 0) op = UOP_SUBW;
            else if (f3 == 5) op = UOP_SRAW;
        } else if (f7 == 1u && f3 == 0u) {
            op = UOP_MULW;
        }
        break;
    case 0x0Fu:
        if (f3 == 0) op = UOP_FENCE_NOP;
        break;
    default:
        break;
    }

    /* Fold rd==0 pure ALU instructions to UOP_FENCE_NOP so fast path skips `if (rd)` */
    if (rd == 0u && op >= UOP_LUI && op <= UOP_MULW &&
        !(op >= UOP_JAL && op <= UOP_SD)) {
        op = UOP_FENCE_NOP;
    }

    ent->tag = pc;
    ent->imm = imm;
    ent->gen = gen;
    ent->raw = raw;
    ent->op = op;
    ent->rd = (uint8_t)rd;
    ent->rs1 = (uint8_t)rs1;
    ent->rs2 = (uint8_t)rs2;
    ent->len = len;
    ent->priv = priv;
}

static inline uint8_t *rv64_fetch_page_fast(rv64_state_t *cpu, uint64_t pc) {
    uint64_t vpn = pc >> 12u;
    uint32_t tgen = cpu->tlb_gen;
    uint32_t priv = cpu->priv;
    if (RV64_LIKELY(cpu->last_ipage_gen == tgen && cpu->last_ipage_priv == priv &&
                    cpu->last_ipage_vpn == vpn)) {
#ifdef RV64_PROFILE
        cpu->prof.ipage_fast_hits++;
#endif
        return cpu->last_ipage_ptr;
    }
    const rv64_tlb_entry_t *ent = &cpu->i_tlb[vpn & RV64_TLB_MASK];
    if (RV64_LIKELY(ent->gen == tgen && ent->vpn == vpn && (ent->perm & cpu->i_tlb_perm))) {
#ifdef RV64_PROFILE
        cpu->prof.itlb_hits++;
#endif
        cpu->last_ipage_vpn = vpn;
        cpu->last_ipage_ptr = ent->host_ptr;
        cpu->last_ipage_gen = tgen;
        cpu->last_ipage_priv = priv;
        return ent->host_ptr;
    }
#ifdef RV64_PROFILE
    cpu->prof.itlb_misses++;
#endif
    return NULL;
}

static __attribute__((noinline)) void rv64_exec_slow(rv64_state_t *cpu, const rv64_dcache_entry_t *ent, uint64_t pc) {
    uint64_t *regs = cpu->regs;
    uint64_t next_pc = pc + ent->len;
    uint32_t rd = ent->rd;
    uint32_t rs1 = ent->rs1;
    uint32_t rs2 = ent->rs2;
    uint32_t insn = (ent->len == 2) ? rv64_decompress((uint16_t)ent->raw) : ent->raw;
    uint32_t opcode = insn & 0x7Fu;
    uint32_t f3     = (insn >> 12) & 0x7u;
    uint32_t f7     = (insn >> 25) & 0x7Fu;
#ifdef RV64_PROFILE
    cpu->prof.slow_opcode_hist[opcode & 0x7Fu]++;
    if (opcode == 0x33u && f7 == 1u) cpu->prof.slow_m64_hist[f3]++;
    else if (opcode == 0x3Bu && f7 == 1u) cpu->prof.slow_m32_hist[f3]++;
    else if (opcode == 0x2Fu) cpu->prof.slow_amo_hist[(f7 >> 2) & 0x1Fu]++;
#endif
    uint64_t rv1    = regs[rs1];
    uint64_t rv2    = regs[rs2];
    uint64_t rval   = 0;
    uint64_t cause  = 0;
    bool write_rd   = false;

    switch (opcode) {
        case 0x37u: rval = imm_u(insn); write_rd = true; break;                /* LUI */
        case 0x17u: rval = pc + imm_u(insn); write_rd = true; break;           /* AUIPC */
        case 0x6Fu: {                                                          /* JAL */
            uint64_t target = pc + imm_j(insn);
            if (target & 1ull) { take_trap(cpu, RV64_CAUSE_INSTR_MISALIGNED, target, pc); goto end_insn; }
            rval = next_pc; write_rd = true; next_pc = target; break;
        }
        case 0x67u: {                                                          /* JALR */
            if (f3 != 0) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
            uint64_t target = (rv1 + imm_i(insn)) & ~1ull;
            rval = next_pc; write_rd = true; next_pc = target; break;
        }
        case 0x63u: {                                                          /* BRANCH */
            bool take = false;
            switch (f3) {
            case 0: take = (rv1 == rv2); break;
            case 1: take = (rv1 != rv2); break;
            case 4: take = ((int64_t)rv1 < (int64_t)rv2); break;
            case 5: take = ((int64_t)rv1 >= (int64_t)rv2); break;
            case 6: take = (rv1 < rv2); break;
            case 7: take = (rv1 >= rv2); break;
            default: take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn;
            }
            if (take) {
                uint64_t target = pc + imm_b(insn);
                if (target & 1ull) { take_trap(cpu, RV64_CAUSE_INSTR_MISALIGNED, target, pc); goto end_insn; }
                next_pc = target;
            }
            break;
        }
        case 0x03u: {                                                          /* LOAD */
            uint64_t addr = rv1 + imm_i(insn);
            uint32_t sz = (f3 == 0 || f3 == 4) ? 1u :
                          (f3 == 1 || f3 == 5) ? 2u :
                          (f3 == 2 || f3 == 6) ? 4u : (f3 == 3) ? 8u : 0u;
            if (sz == 0) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
            uint64_t v = 0;
            if (!rv64_vread(cpu, addr, sz, &v, &cause)) { take_trap(cpu, cause, addr, pc); goto end_insn; }
            if (f3 == 0) rval = (uint64_t)(int64_t)(int8_t)(v & 0xFFu);
            else if (f3 == 1) rval = (uint64_t)(int64_t)(int16_t)(v & 0xFFFFu);
            else if (f3 == 2) rval = sext32((uint32_t)v);
            else rval = v;
            write_rd = true;
            break;
        }
        case 0x23u: {                                                          /* STORE */
            uint64_t addr = rv1 + imm_s(insn);
            uint32_t sz = (f3 == 0) ? 1u : (f3 == 1) ? 2u : (f3 == 2) ? 4u : (f3 == 3) ? 8u : 0u;
            if (sz == 0) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
            if (!rv64_vwrite(cpu, addr, sz, rv2, &cause)) { take_trap(cpu, cause, addr, pc); goto end_insn; }
            break;
        }
        case 0x13u: {                                                          /* OP-IMM */
            uint64_t imm = imm_i(insn);
            uint32_t shamt6 = (insn >> 20) & 0x3Fu;
            switch (f3) {
            case 0: rval = rv1 + imm; break;
            case 2: rval = ((int64_t)rv1 < (int64_t)imm) ? 1u : 0u; break;
            case 3: rval = (rv1 < imm) ? 1u : 0u; break;
            case 4: rval = rv1 ^ imm; break;
            case 6: rval = rv1 | imm; break;
            case 7: rval = rv1 & imm; break;
            case 1: rval = rv1 << shamt6; break;
            case 5:
                rval = ((insn >> 30) & 1u) ? (uint64_t)((int64_t)rv1 >> shamt6) : (rv1 >> shamt6);
                break;
            }
            write_rd = true;
            break;
        }
        case 0x1Bu: {                                                          /* OP-IMM-32 */
            uint32_t w = (uint32_t)rv1;
            uint32_t shamt5 = (insn >> 20) & 0x1Fu;
            switch (f3) {
            case 0: rval = sext32(w + (uint32_t)imm_i(insn)); break;           /* ADDIW */
            case 1: rval = sext32(w << shamt5); break;                         /* SLLIW */
            case 5:
                rval = ((insn >> 30) & 1u) ? sext32((uint32_t)((int32_t)w >> shamt5)) : sext32(w >> shamt5);
                break;
            default: take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn;
            }
            write_rd = true;
            break;
        }
        case 0x33u: {                                                          /* OP (RV64I + RV64M) */
            if (f7 == 1u) {
                if (!exec_m64(f3, rv1, rv2, &rval)) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                write_rd = true;
                break;
            }
            if (f7 == 0u) {
                switch (f3) {
                case 0: rval = rv1 + rv2; break;
                case 1: rval = rv1 << (rv2 & 0x3Fu); break;
                case 2: rval = ((int64_t)rv1 < (int64_t)rv2) ? 1u : 0u; break;
                case 3: rval = (rv1 < rv2) ? 1u : 0u; break;
                case 4: rval = rv1 ^ rv2; break;
                case 5: rval = rv1 >> (rv2 & 0x3Fu); break;
                case 6: rval = rv1 | rv2; break;
                case 7: rval = rv1 & rv2; break;
                }
            } else if (f7 == 0x20u && f3 == 0u) {
                rval = rv1 - rv2;
            } else if (f7 == 0x20u && f3 == 5u) {
                rval = (uint64_t)((int64_t)rv1 >> (rv2 & 0x3Fu));
            } else {
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            write_rd = true;
            break;
        }
        case 0x3Bu: {                                                          /* OP-32 (RV64I + RV64M) */
            uint32_t a = (uint32_t)rv1, b = (uint32_t)rv2;
            if (f7 == 1u) {
                if (!exec_m32(f3, a, b, &rval)) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                write_rd = true;
                break;
            }
            if (f7 == 0u) {
                switch (f3) {
                case 0: rval = sext32(a + b); break;
                case 1: rval = sext32(a << (b & 0x1Fu)); break;
                case 5: rval = sext32(a >> (b & 0x1Fu)); break;
                default: take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn;
                }
            } else if (f7 == 0x20u && f3 == 0u) {
                rval = sext32(a - b);
            } else if (f7 == 0x20u && f3 == 5u) {
                rval = sext32((uint32_t)((int32_t)a >> (b & 0x1Fu)));
            } else {
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            write_rd = true;
            break;
        }
        case 0x07u: {                                                          /* LOAD-FP (RV64F/D) */
            bool trapped = false;
            uint64_t tval = 0;
            if (!rv64_exec_fp_load(cpu, insn, pc, &cause, &tval, &trapped)) {
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            if (trapped) { take_trap(cpu, cause, tval, pc); goto end_insn; }
            break;
        }
        case 0x27u: {                                                          /* STORE-FP (RV64F/D) */
            bool trapped = false;
            uint64_t tval = 0;
            if (!rv64_exec_fp_store(cpu, insn, pc, &cause, &tval, &trapped)) {
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            if (trapped) { take_trap(cpu, cause, tval, pc); goto end_insn; }
            break;
        }
        case 0x43u:
        case 0x47u:
        case 0x4Bu:
        case 0x4Fu:                                                            /* FMADD/FMSUB/FNMSUB/FNMADD */
            if (!rv64_exec_fp_fma(cpu, insn, opcode)) {
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            break;
        case 0x53u:                                                            /* OP-FP (RV64F/D) */
            if (!rv64_exec_fp_op(cpu, insn)) {
                take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            break;
        case 0x0Fu: /* FENCE / FENCE.I */
            if (f3 == 1u) rv64_icache_flush(cpu);
            break;
        case 0x2Fu: {                                                          /* AMO (RV64A) */
            if (f3 != 2u && f3 != 3u) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
            uint32_t f5 = f7 >> 2;
            uint32_t sz = (f3 == 3u) ? 8u : 4u;
            uint64_t addr = rv1;
            if (addr & (sz - 1u)) { take_trap(cpu, RV64_CAUSE_STORE_MISALIGNED, addr, pc); goto end_insn; }
            uint64_t pa = 0;
            if (!rv64_translate(cpu, addr, (f5 == 0x02u) ? RV64_ACC_LOAD : RV64_ACC_STORE, &pa, &cause)) {
                take_trap(cpu, cause, addr, pc); goto end_insn;
            }
            if (f5 == 0x02u) { /* LR */
                uint64_t old = 0;
                if (!rv64_phys_read(cpu, pa, sz, &old)) { take_trap(cpu, RV64_CAUSE_LOAD_ACCESS, addr, pc); goto end_insn; }
                cpu->reservation_addr = pa;
                cpu->reservation_valid = true;
                rval = (sz == 4) ? sext32((uint32_t)old) : old;
                write_rd = true;
                break;
            }
            if (f5 == 0x03u) { /* SC */
                if (cpu->reservation_valid && cpu->reservation_addr == pa) {
                    if (!rv64_phys_write(cpu, pa, sz, rv2)) { take_trap(cpu, RV64_CAUSE_STORE_ACCESS, addr, pc); goto end_insn; }
                    rval = 0;
                } else {
                    rval = 1;
                }
                cpu->reservation_valid = false;
                write_rd = true;
                break;
            }
            uint64_t old = 0;
            if (!rv64_phys_read(cpu, pa, sz, &old)) { take_trap(cpu, RV64_CAUSE_STORE_ACCESS, addr, pc); goto end_insn; }
            uint64_t nw = old;
            if (sz == 4) {
                uint32_t o32 = (uint32_t)old, v32 = (uint32_t)rv2;
                switch (f5) {
                case 0x01u: nw = v32; break;
                case 0x00u: nw = o32 + v32; break;
                case 0x04u: nw = o32 ^ v32; break;
                case 0x0Cu: nw = o32 & v32; break;
                case 0x08u: nw = o32 | v32; break;
                case 0x10u: nw = ((int32_t)o32 < (int32_t)v32) ? o32 : v32; break;
                case 0x14u: nw = ((int32_t)o32 > (int32_t)v32) ? o32 : v32; break;
                case 0x18u: nw = (o32 < v32) ? o32 : v32; break;
                case 0x1Cu: nw = (o32 > v32) ? o32 : v32; break;
                default: take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn;
                }
                rval = sext32(o32);
            } else {
                switch (f5) {
                case 0x01u: nw = rv2; break;
                case 0x00u: nw = old + rv2; break;
                case 0x04u: nw = old ^ rv2; break;
                case 0x0Cu: nw = old & rv2; break;
                case 0x08u: nw = old | rv2; break;
                case 0x10u: nw = ((int64_t)old < (int64_t)rv2) ? old : rv2; break;
                case 0x14u: nw = ((int64_t)old > (int64_t)rv2) ? old : rv2; break;
                case 0x18u: nw = (old < rv2) ? old : rv2; break;
                case 0x1Cu: nw = (old > rv2) ? old : rv2; break;
                default: take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn;
                }
                rval = old;
            }
            if (!rv64_phys_write(cpu, pa, sz, nw)) { take_trap(cpu, RV64_CAUSE_STORE_ACCESS, addr, pc); goto end_insn; }
            write_rd = true;
            break;
        }
        case 0x73u: {                                                          /* SYSTEM + Zicsr */
            if (f3 == 0) {
                if (insn == 0x00000073u) { /* ECALL */
                    if (cpu->use_builtin_sbi && cpu->priv == RV64_PRIV_S) {
#ifdef RV64_PROFILE
                        cpu->prof.ecall_sbi_count++;
#endif
                        rv64_sbi_handle_ecall(cpu);
                        goto end_insn;
                    }
                    uint64_t ec = (cpu->priv == RV64_PRIV_U) ? RV64_CAUSE_ECALL_U :
                                  (cpu->priv == RV64_PRIV_S) ? RV64_CAUSE_ECALL_S : RV64_CAUSE_ECALL_M;
                    take_trap(cpu, ec, 0, pc);
                    goto end_insn;
                } else if (insn == 0x00100073u) { /* EBREAK */
                    take_trap(cpu, RV64_CAUSE_BREAKPOINT, pc, pc);
                    goto end_insn;
                } else if (insn == 0x30200073u) { /* MRET */
                    uint64_t ms = cpu->mstatus;
                    uint32_t mpp = (uint32_t)((ms & RV64_MSTATUS_MPP_MASK) >> RV64_MSTATUS_MPP_SHFT);
                    bool mpie = (ms & RV64_MSTATUS_MPIE) != 0;
                    ms &= ~(RV64_MSTATUS_MIE | RV64_MSTATUS_MPP_MASK);
                    if (mpie) ms |= RV64_MSTATUS_MIE;
                    ms |= RV64_MSTATUS_MPIE;
                    if (mpp != RV64_PRIV_M) ms &= ~RV64_MSTATUS_MPRV;
                    cpu->mstatus = ms;
                    cpu->priv = mpp;
                    rv64_update_mmu_perm(cpu);
#ifdef RV64_PROFILE
                    cpu->prof.mret_count++;
                    cpu->prof.tlb_flush_all_mret++;
#endif
                    rv64_tlb_flush_all(cpu);
                    next_pc = cpu->mepc;
                } else if (insn == 0x10200073u) { /* SRET */
#ifdef RV64_PROFILE
                    cpu->prof.sret_count++;
#endif
                    uint64_t ms = cpu->mstatus;
                    uint32_t spp = (ms & RV64_MSTATUS_SPP) ? RV64_PRIV_S : RV64_PRIV_U;
                    bool spie = (ms & RV64_MSTATUS_SPIE) != 0;
                    ms &= ~(RV64_MSTATUS_SIE | RV64_MSTATUS_SPP);
                    if (spie) ms |= RV64_MSTATUS_SIE;
                    ms |= RV64_MSTATUS_SPIE;
                    cpu->mstatus = ms;
                    cpu->priv = spp;
                    rv64_update_mmu_perm(cpu);
                    next_pc = cpu->sepc;
                } else if (insn == 0x10500073u) { /* WFI */
                    cpu->pc = next_pc;
                    cpu->wfi = true;
                    cpu->status = RV64_STATUS_WFI;
                    return;
                } else if ((insn & 0xFE007FFFu) == 0x12000073u) { /* SFENCE.VMA */
#ifdef RV64_PROFILE
                    if (rs2 != 0) cpu->prof.sfence_asid_nonzero++;
                    if (rs1 == 0) cpu->prof.tlb_flush_all_sfence++;
#endif
                    if (rs1 == 0) {
                        if (rs2 == 0) rv64_tlb_flush_all(cpu);
                        else rv64_tlb_flush_asid(cpu);
                    } else {
                        rv64_tlb_flush_vaddr(cpu, rv1);
                    }
                } else {
                    take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
            } else {
#ifdef RV64_PROFILE
                cpu->prof.slow_csr_count++;
#endif
                uint32_t csr = insn >> 20;
                uint64_t src = (f3 & 4u) ? (uint64_t)rs1 : rv1;
                uint64_t old = 0;
                if (!csr_read(cpu, csr, &old)) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                bool do_write = true;
                uint64_t nw = old;
                switch (f3 & 3u) {
                case 1: nw = src; break;
                case 2: nw = old | src; do_write = (rs1 != 0); break;
                case 3: nw = old & ~src; do_write = (rs1 != 0); break;
                default: take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn;
                }
                if (do_write && !csr_write(cpu, csr, nw)) { take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = old;
                write_rd = true;
            }
            break;
        }
        default:
            take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, insn, pc);
            goto end_insn;
        }

        if (write_rd && rd != 0) regs[rd] = rval;
        cpu->pc = next_pc;
    end_insn:
        regs[0] = 0;
}

static rv64_status_t rv64_run_switch(rv64_state_t *cpu, uint32_t max_instructions) {
    uint64_t *regs = cpu->regs;
    rv64_dcache_entry_t *dcache = cpu->dcache;
    const rv64_tlb_entry_t *r_tlb = cpu->r_tlb;
    const rv64_tlb_entry_t *w_tlb = cpu->w_tlb;

    uint64_t pc = cpu->pc;
    uint64_t base_instret = cpu->instret;
    uint32_t tlb_gen = cpu->tlb_gen;
    uint32_t priv = cpu->priv;
    uint32_t icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
    uint32_t d_tlb_perm = cpu->d_tlb_perm;
    uint32_t res_valid = cpu->reservation_valid ? 1u : 0u;
    uint32_t jit_en = cpu->jit_enabled ? 1u : 0u;
    uint32_t irq_tick = 0;

    if (RV64_UNLIKELY((cpu->mip & cpu->mie) != 0)) {
        cpu->pc = pc;
        if (check_interrupts(cpu)) {
            if (cpu->status != RV64_STATUS_OK) return cpu->status;
            pc = cpu->pc;
            priv = cpu->priv;
            icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
            d_tlb_perm = cpu->d_tlb_perm;
        }
    }
    if (RV64_UNLIKELY(cpu->wfi)) {
        cpu->status = RV64_STATUS_WFI;
        return RV64_STATUS_WFI;
    }

#define SW_SYNC_STEP(s) do { cpu->instret = base_instret + (s); cpu->cycle = cpu->instret; } while (0)
#define SW_POLL_IRQ(s) do { \
    if (RV64_UNLIKELY((++irq_tick & 255u) == 0u)) { \
        if (RV64_UNLIKELY((cpu->mip & cpu->mie) != 0u)) { \
            cpu->pc = pc; \
            if (check_interrupts(cpu)) { \
                if (cpu->status != RV64_STATUS_OK) { SW_SYNC_STEP(s); return cpu->status; } \
                pc = cpu->pc; \
                priv = cpu->priv; \
                icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; \
                d_tlb_perm = cpu->d_tlb_perm; \
            } \
        } \
    } \
} while (0)

    uint32_t step = 0;
    while (step < max_instructions) {
        rv64_dcache_entry_t local_ent;
        rv64_dcache_entry_t *ent = dcache ? &dcache[(pc >> 1u) & RV64_DCACHE_MASK] : &local_ent;

        if (!dcache || RV64_UNLIKELY(((ent->tag ^ pc) | (uint64_t)(ent->gen ^ icache_gen) | (uint64_t)(ent->priv ^ priv)) != 0ull)) {
            SW_POLL_IRQ(step);
#ifdef RV64_PROFILE
            cpu->prof.dcache_misses++;
            if (dcache) {
                if (ent->gen != icache_gen) cpu->prof.dcache_miss_gen++;
                else if (ent->priv != priv) cpu->prof.dcache_miss_priv++;
                else cpu->prof.dcache_miss_tag++;
            }
#endif
            if (RV64_UNLIKELY(pc & 1ull)) {
                SW_SYNC_STEP(step);
                take_trap(cpu, RV64_CAUSE_INSTR_MISALIGNED, pc, pc);
                if (cpu->status != RV64_STATUS_OK) return cpu->status;
                pc = cpu->pc;
                priv = cpu->priv;
                icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
                d_tlb_perm = cpu->d_tlb_perm;
                continue;
            }

            uint16_t lo = 0;
            uint16_t hi = 0;
            uint32_t off = (uint32_t)(pc & 0xFFFull);
            uint8_t *page_ptr = rv64_fetch_page_fast(cpu, pc);
            uint32_t raw = 0;
            uint32_t insn = 0;
            uint8_t len = 0;

            if (RV64_LIKELY(page_ptr != NULL && off <= 4092u)) {
                lo = (uint16_t)rv64_ld_le(page_ptr + off, 2);
                if ((lo & 3u) != 3u) {
                    insn = rv64_decompress(lo);
                    if (RV64_UNLIKELY(insn == 0)) {
                        step++;
                        SW_SYNC_STEP(step);
                        take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, lo, pc);
                        if (cpu->status != RV64_STATUS_OK) return cpu->status;
                        pc = cpu->pc;
                        priv = cpu->priv;
                        icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
                        d_tlb_perm = cpu->d_tlb_perm;
                        continue;
                    }
                    raw = lo;
                    len = 2;
                } else {
                    hi = (uint16_t)rv64_ld_le(page_ptr + off + 2u, 2);
                    raw = (uint32_t)lo | ((uint32_t)hi << 16);
                    insn = raw;
                    len = 4;
                }
            } else {
                uint64_t cause = 0;
                if (!rv64_vfetch16(cpu, pc, &lo, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, pc, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc;
                    priv = cpu->priv;
                    icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
                    d_tlb_perm = cpu->d_tlb_perm;
                    continue;
                }
                if ((lo & 3u) != 3u) {
                    insn = rv64_decompress(lo);
                    if (RV64_UNLIKELY(insn == 0)) {
                        step++;
                        SW_SYNC_STEP(step);
                        take_trap(cpu, RV64_CAUSE_ILLEGAL_INSTR, lo, pc);
                        if (cpu->status != RV64_STATUS_OK) return cpu->status;
                        pc = cpu->pc;
                        priv = cpu->priv;
                        icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
                        d_tlb_perm = cpu->d_tlb_perm;
                        continue;
                    }
                    raw = lo;
                    len = 2;
                } else {
                    if (!rv64_vfetch16(cpu, pc + 2u, &hi, &cause)) {
                        SW_SYNC_STEP(step);
                        take_trap(cpu, cause, pc + 2u, pc);
                        if (cpu->status != RV64_STATUS_OK) return cpu->status;
                        pc = cpu->pc;
                        priv = cpu->priv;
                        icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
                        d_tlb_perm = cpu->d_tlb_perm;
                        continue;
                    }
                    raw = (uint32_t)lo | ((uint32_t)hi << 16);
                    insn = raw;
                    len = 4;
                }
            }

            rv64_decode_uop(ent, pc, insn, raw, len, icache_gen, (uint8_t)priv);
        }
#ifdef RV64_PROFILE
        else { cpu->prof.dcache_hits++; }
        if (ent->op < 64u) cpu->prof.uop_hist[ent->op]++;
#endif

        step++;
        uint64_t next_pc = pc + ent->len;
        uint32_t rd = ent->rd;
        uint32_t rs1 = ent->rs1;
        uint32_t rs2 = ent->rs2;
        uint64_t imm = ent->imm;

#define SW_BACK_EDGE(old_pc, new_pc, s) do { \
    if (RV64_UNLIKELY(jit_en && pc == (new_pc) && (new_pc) < (old_pc))) { \
        uint32_t _h = (uint32_t)(((new_pc) >> 1u) & RV64_JIT_TAB_MASK); \
        uint8_t _jst = cpu->jit_tab_state[_h]; \
        if (cpu->jit_tab_pc[_h] == (new_pc)) { \
            if (_jst == RV64_JIT_COMPILED) { \
                cpu->pc = (new_pc); \
                cpu->jit_hot_pc = (new_pc); \
                SW_SYNC_STEP(s); \
                cpu->status = RV64_STATUS_JIT_REQ; \
                return RV64_STATUS_JIT_REQ; \
            } \
            if (_jst == RV64_JIT_BLACKLIST) break; \
        } \
        if (RV64_UNLIKELY(++cpu->jit_hot_hits[_h] >= 512u)) { \
            cpu->jit_hot_hits[_h] = 0u; \
            cpu->pc = (new_pc); \
            cpu->jit_hot_pc = (new_pc); \
            SW_SYNC_STEP(s); \
            cpu->status = RV64_STATUS_JIT_REQ; \
            return RV64_STATUS_JIT_REQ; \
        } \
    } \
} while (0)

        switch (ent->op) {
        case UOP_LUI:   regs[rd] = imm; pc = next_pc; continue;
        case UOP_AUIPC: regs[rd] = imm; pc = next_pc; continue;
        case UOP_JAL: {
            uint64_t old_pc = pc;
            if (rd) regs[rd] = next_pc;
            pc = imm;
            SW_POLL_IRQ(step);
            SW_BACK_EDGE(old_pc, imm, step);
            continue;
        }
        case UOP_JALR: {
            uint64_t target = (regs[rs1] + imm) & ~1ull;
            if (rd) regs[rd] = next_pc;
            pc = target;
            SW_POLL_IRQ(step);
            continue;
        }
        case UOP_BEQ:  if (regs[rs1] == regs[rs2]) { uint64_t old_pc = pc; pc = imm; SW_POLL_IRQ(step); SW_BACK_EDGE(old_pc, imm, step); } else { pc = next_pc; SW_POLL_IRQ(step); } continue;
        case UOP_BNE:  if (regs[rs1] != regs[rs2]) { uint64_t old_pc = pc; pc = imm; SW_POLL_IRQ(step); SW_BACK_EDGE(old_pc, imm, step); } else { pc = next_pc; SW_POLL_IRQ(step); } continue;
        case UOP_BLT:  if ((int64_t)regs[rs1] < (int64_t)regs[rs2]) { uint64_t old_pc = pc; pc = imm; SW_POLL_IRQ(step); SW_BACK_EDGE(old_pc, imm, step); } else { pc = next_pc; SW_POLL_IRQ(step); } continue;
        case UOP_BGE:  if ((int64_t)regs[rs1] >= (int64_t)regs[rs2]) { uint64_t old_pc = pc; pc = imm; SW_POLL_IRQ(step); SW_BACK_EDGE(old_pc, imm, step); } else { pc = next_pc; SW_POLL_IRQ(step); } continue;
        case UOP_BLTU: if (regs[rs1] < regs[rs2]) { uint64_t old_pc = pc; pc = imm; SW_POLL_IRQ(step); SW_BACK_EDGE(old_pc, imm, step); } else { pc = next_pc; SW_POLL_IRQ(step); } continue;
        case UOP_BGEU: if (regs[rs1] >= regs[rs2]) { uint64_t old_pc = pc; pc = imm; SW_POLL_IRQ(step); SW_BACK_EDGE(old_pc, imm, step); } else { pc = next_pc; SW_POLL_IRQ(step); } continue;
#undef SW_BACK_EDGE

        case UOP_ADDI:  regs[rd] = regs[rs1] + imm; pc = next_pc; continue;
        case UOP_SLTI:  regs[rd] = ((int64_t)regs[rs1] < (int64_t)imm) ? 1u : 0u; pc = next_pc; continue;
        case UOP_SLTIU: regs[rd] = (regs[rs1] < imm) ? 1u : 0u; pc = next_pc; continue;
        case UOP_XORI:  regs[rd] = regs[rs1] ^ imm; pc = next_pc; continue;
        case UOP_ORI:   regs[rd] = regs[rs1] | imm; pc = next_pc; continue;
        case UOP_ANDI:  regs[rd] = regs[rs1] & imm; pc = next_pc; continue;
        case UOP_SLLI:  regs[rd] = regs[rs1] << imm; pc = next_pc; continue;
        case UOP_SRLI:  regs[rd] = regs[rs1] >> imm; pc = next_pc; continue;
        case UOP_SRAI:  regs[rd] = (uint64_t)((int64_t)regs[rs1] >> imm); pc = next_pc; continue;
        case UOP_ADDIW: regs[rd] = sext32((uint32_t)regs[rs1] + (uint32_t)imm); pc = next_pc; continue;
        case UOP_SLLIW: regs[rd] = sext32((uint32_t)regs[rs1] << imm); pc = next_pc; continue;
        case UOP_SRLIW: regs[rd] = sext32((uint32_t)regs[rs1] >> imm); pc = next_pc; continue;
        case UOP_SRAIW: regs[rd] = sext32((uint32_t)((int32_t)regs[rs1] >> imm)); pc = next_pc; continue;

        case UOP_ADD:  regs[rd] = regs[rs1] + regs[rs2]; pc = next_pc; continue;
        case UOP_SUB:  regs[rd] = regs[rs1] - regs[rs2]; pc = next_pc; continue;
        case UOP_SLL:  regs[rd] = regs[rs1] << (regs[rs2] & 0x3Fu); pc = next_pc; continue;
        case UOP_SLT:  regs[rd] = ((int64_t)regs[rs1] < (int64_t)regs[rs2]) ? 1u : 0u; pc = next_pc; continue;
        case UOP_SLTU: regs[rd] = (regs[rs1] < regs[rs2]) ? 1u : 0u; pc = next_pc; continue;
        case UOP_XOR:  regs[rd] = regs[rs1] ^ regs[rs2]; pc = next_pc; continue;
        case UOP_SRL:  regs[rd] = regs[rs1] >> (regs[rs2] & 0x3Fu); pc = next_pc; continue;
        case UOP_SRA:  regs[rd] = (uint64_t)((int64_t)regs[rs1] >> (regs[rs2] & 0x3Fu)); pc = next_pc; continue;
        case UOP_OR:   regs[rd] = regs[rs1] | regs[rs2]; pc = next_pc; continue;
        case UOP_AND:  regs[rd] = regs[rs1] & regs[rs2]; pc = next_pc; continue;
        case UOP_ADDW: regs[rd] = sext32((uint32_t)regs[rs1] + (uint32_t)regs[rs2]); pc = next_pc; continue;
        case UOP_SUBW: regs[rd] = sext32((uint32_t)regs[rs1] - (uint32_t)regs[rs2]); pc = next_pc; continue;
        case UOP_SLLW: regs[rd] = sext32((uint32_t)regs[rs1] << (regs[rs2] & 0x1Fu)); pc = next_pc; continue;
        case UOP_SRLW: regs[rd] = sext32((uint32_t)regs[rs1] >> (regs[rs2] & 0x1Fu)); pc = next_pc; continue;
        case UOP_SRAW: regs[rd] = sext32((uint32_t)((int32_t)regs[rs1] >> (regs[rs2] & 0x1Fu))); pc = next_pc; continue;
        case UOP_MUL:  regs[rd] = regs[rs1] * regs[rs2]; pc = next_pc; continue;
        case UOP_MULW: regs[rd] = sext32((uint32_t)regs[rs1] * (uint32_t)regs[rs2]); pc = next_pc; continue;
        case UOP_FENCE_NOP: pc = next_pc; continue;

        case UOP_LD: {
            uint64_t addr = regs[rs1] + imm;
            uint8_t *hp = ((addr & 0xFFFull) <= 4088u) ? rv64_tlb_lookup_fast(r_tlb, tlb_gen, d_tlb_perm, addr, NULL) : NULL;
            uint64_t v;
            if (RV64_LIKELY(hp != NULL)) {
#ifdef RV64_PROFILE
                cpu->prof.rtlb_hits++;
#endif
                __builtin_memcpy(&v, hp, 8);
            } else {
#ifdef RV64_PROFILE
                cpu->prof.rtlb_misses++;
#endif
                uint64_t cause = 0;
                if (!rv64_vread(cpu, addr, 8, &v, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
            }
            regs[rd] = v; regs[0] = 0;
            pc = next_pc;
            continue;
        }
        case UOP_LW:
        case UOP_LWU: {
            uint64_t addr = regs[rs1] + imm;
            uint8_t *hp = ((addr & 0xFFFull) <= 4092u) ? rv64_tlb_lookup_fast(r_tlb, tlb_gen, d_tlb_perm, addr, NULL) : NULL;
            uint32_t w;
            if (RV64_LIKELY(hp != NULL)) {
                __builtin_memcpy(&w, hp, 4);
            } else {
                uint64_t v = 0, cause = 0;
                if (!rv64_vread(cpu, addr, 4, &v, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                w = (uint32_t)v;
            }
            regs[rd] = (ent->op == UOP_LW) ? sext32(w) : (uint64_t)w; regs[0] = 0;
            pc = next_pc;
            continue;
        }
        case UOP_LH:
        case UOP_LHU: {
            uint64_t addr = regs[rs1] + imm;
            uint8_t *hp = ((addr & 0xFFFull) <= 4094u) ? rv64_tlb_lookup_fast(r_tlb, tlb_gen, d_tlb_perm, addr, NULL) : NULL;
            uint16_t h;
            if (RV64_LIKELY(hp != NULL)) {
                __builtin_memcpy(&h, hp, 2);
            } else {
                uint64_t v = 0, cause = 0;
                if (!rv64_vread(cpu, addr, 2, &v, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                h = (uint16_t)v;
            }
            regs[rd] = (ent->op == UOP_LH) ? (uint64_t)(int64_t)(int16_t)h : (uint64_t)h; regs[0] = 0;
            pc = next_pc;
            continue;
        }
        case UOP_LB:
        case UOP_LBU: {
            uint64_t addr = regs[rs1] + imm;
            uint8_t *hp = rv64_tlb_lookup_fast(r_tlb, tlb_gen, d_tlb_perm, addr, NULL);
            uint8_t b;
            if (RV64_LIKELY(hp != NULL)) {
                b = hp[0];
            } else {
                uint64_t v = 0, cause = 0;
                if (!rv64_vread(cpu, addr, 1, &v, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                b = (uint8_t)v;
            }
            regs[rd] = (ent->op == UOP_LB) ? (uint64_t)(int64_t)(int8_t)b : (uint64_t)b; regs[0] = 0;
            pc = next_pc;
            continue;
        }
        case UOP_SD: {
            uint64_t addr = regs[rs1] + imm;
            uint64_t val = regs[rs2];
            uint64_t pa_page = 0;
            uint8_t *hp = ((addr & 0xFFFull) <= 4088u) ? rv64_tlb_lookup_fast(w_tlb, tlb_gen, d_tlb_perm, addr, res_valid ? &pa_page : NULL) : NULL;
            if (RV64_LIKELY(hp != NULL)) {
#ifdef RV64_PROFILE
                cpu->prof.wtlb_hits++;
                if (res_valid) cpu->prof.res_check_active++;
#endif
                __builtin_memcpy(hp, &val, 8);
                if (RV64_UNLIKELY(res_valid)) {
                    uint64_t pa = pa_page + (addr & 0xFFFull);
                    if (pa < cpu->reservation_addr + 8u && pa + 8u > cpu->reservation_addr) {
                        cpu->reservation_valid = false; res_valid = 0u;
                    }
                }
            } else {
#ifdef RV64_PROFILE
                cpu->prof.wtlb_misses++;
#endif
                uint64_t cause = 0;
                if (!rv64_vwrite(cpu, addr, 8, val, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                if (RV64_UNLIKELY(cpu->status != RV64_STATUS_OK)) {
                    cpu->pc = next_pc; SW_SYNC_STEP(step);
                    return cpu->status;
                }
            }
            pc = next_pc;
            continue;
        }
        case UOP_SW: {
            uint64_t addr = regs[rs1] + imm;
            uint32_t val = (uint32_t)regs[rs2];
            uint64_t pa_page = 0;
            uint8_t *hp = ((addr & 0xFFFull) <= 4092u) ? rv64_tlb_lookup_fast(w_tlb, tlb_gen, d_tlb_perm, addr, res_valid ? &pa_page : NULL) : NULL;
            if (RV64_LIKELY(hp != NULL)) {
                __builtin_memcpy(hp, &val, 4);
                if (RV64_UNLIKELY(res_valid)) {
                    uint64_t pa = pa_page + (addr & 0xFFFull);
                    if (pa < cpu->reservation_addr + 8u && pa + 4u > cpu->reservation_addr) {
                        cpu->reservation_valid = false; res_valid = 0u;
                    }
                }
            } else {
                uint64_t cause = 0;
                if (!rv64_vwrite(cpu, addr, 4, val, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                if (RV64_UNLIKELY(cpu->status != RV64_STATUS_OK)) {
                    cpu->pc = next_pc; SW_SYNC_STEP(step);
                    return cpu->status;
                }
            }
            pc = next_pc;
            continue;
        }
        case UOP_SH: {
            uint64_t addr = regs[rs1] + imm;
            uint16_t val = (uint16_t)regs[rs2];
            uint64_t pa_page = 0;
            uint8_t *hp = ((addr & 0xFFFull) <= 4094u) ? rv64_tlb_lookup_fast(w_tlb, tlb_gen, d_tlb_perm, addr, res_valid ? &pa_page : NULL) : NULL;
            if (RV64_LIKELY(hp != NULL)) {
                __builtin_memcpy(hp, &val, 2);
                if (RV64_UNLIKELY(res_valid)) {
                    uint64_t pa = pa_page + (addr & 0xFFFull);
                    if (pa < cpu->reservation_addr + 8u && pa + 2u > cpu->reservation_addr) {
                        cpu->reservation_valid = false; res_valid = 0u;
                    }
                }
            } else {
                uint64_t cause = 0;
                if (!rv64_vwrite(cpu, addr, 2, val, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                if (RV64_UNLIKELY(cpu->status != RV64_STATUS_OK)) {
                    cpu->pc = next_pc; SW_SYNC_STEP(step);
                    return cpu->status;
                }
            }
            pc = next_pc;
            continue;
        }
        case UOP_SB: {
            uint64_t addr = regs[rs1] + imm;
            uint8_t val = (uint8_t)regs[rs2];
            uint64_t pa_page = 0;
            uint8_t *hp = rv64_tlb_lookup_fast(w_tlb, tlb_gen, d_tlb_perm, addr, res_valid ? &pa_page : NULL);
            if (RV64_LIKELY(hp != NULL)) {
                hp[0] = val;
                if (RV64_UNLIKELY(res_valid)) {
                    uint64_t pa = pa_page + (addr & 0xFFFull);
                    if (pa < cpu->reservation_addr + 8u && pa + 1u > cpu->reservation_addr) {
                        cpu->reservation_valid = false; res_valid = 0u;
                    }
                }
            } else {
                uint64_t cause = 0;
                if (!rv64_vwrite(cpu, addr, 1, val, &cause)) {
                    SW_SYNC_STEP(step);
                    take_trap(cpu, cause, addr, pc);
                    if (cpu->status != RV64_STATUS_OK) return cpu->status;
                    pc = cpu->pc; priv = cpu->priv; icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen; d_tlb_perm = cpu->d_tlb_perm; continue;
                }
                if (RV64_UNLIKELY(cpu->status != RV64_STATUS_OK)) {
                    cpu->pc = next_pc; SW_SYNC_STEP(step);
                    return cpu->status;
                }
            }
            pc = next_pc;
            continue;
        }

        default: /* UOP_SLOW: M/A/F/D/CSR/SYSTEM/FENCE.I */
            break;
        }

        /* Sync locals before falling into full-featured slow path */
        cpu->pc = pc;
        SW_SYNC_STEP(step);

        rv64_exec_slow(cpu, ent, pc);
        if (cpu->status != RV64_STATUS_OK) return cpu->status;
        pc = cpu->pc;
        base_instret = cpu->instret - step;
        tlb_gen = cpu->tlb_gen;
        priv = cpu->priv;
        icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
        d_tlb_perm = cpu->d_tlb_perm;
        res_valid = cpu->reservation_valid ? 1u : 0u;
        if (RV64_UNLIKELY((cpu->mip & cpu->mie) != 0)) {
            if (check_interrupts(cpu)) {
                if (cpu->status != RV64_STATUS_OK) return cpu->status;
                pc = cpu->pc;
                priv = cpu->priv;
                icache_gen = (priv == RV64_PRIV_U) ? cpu->u_icache_gen : cpu->icache_gen;
                d_tlb_perm = cpu->d_tlb_perm;
            }
        }
    }
    cpu->pc = pc;
    SW_SYNC_STEP(step);
    return cpu->status;
#undef SW_SYNC_STEP
#undef SW_POLL_IRQ
}

#ifdef RV64_TAILCALL
#include "rv64_tc.inc"
#endif


rv64_status_t rv64_run(rv64_state_t *cpu, uint32_t max_instructions) {
    if (RV64_UNLIKELY(cpu->status == RV64_STATUS_POWEROFF ||
                      cpu->status == RV64_STATUS_REBOOT ||
                      cpu->status == RV64_STATUS_FAULT)) {
        return cpu->status;
    }
    cpu->status = RV64_STATUS_OK;
#ifdef RV64_TAILCALL
    if (RV64_LIKELY(cpu->dcache != NULL)) {
        return rv64_run_tc(cpu, max_instructions);
    }
#endif
    return rv64_run_switch(cpu, max_instructions);
}
