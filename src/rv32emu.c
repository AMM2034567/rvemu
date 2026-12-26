#include "rv32emu.h"

/* RISC-V MISA for RV32IMA: MXL=1 (32-bit), A=bit0, I=bit8, M=bit12 */
#define RV32_MISA_VALUE  ((1u << 30) | (1u << 12) | (1u << 8) | (1u << 0))

/* mstatus bit masks */
#define MSTATUS_MIE      (1u << 3)
#define MSTATUS_MPIE     (1u << 7)
#define MSTATUS_MPP_MASK (3u << 11)
#define MSTATUS_MPP_SHFT 11

/* mip / mie bit masks */
#define MIP_MSIP         (1u << 3)
#define MIP_MTIP         (1u << 7)
#define MIP_MEIP         (1u << 11)

/* Exception causes */
#define CAUSE_INSTR_ADDR_MISALIGNED 0u
#define CAUSE_INSTR_ACCESS_FAULT    1u
#define CAUSE_ILLEGAL_INSTR         2u
#define CAUSE_BREAKPOINT            3u
#define CAUSE_LOAD_ADDR_MISALIGNED  4u
#define CAUSE_LOAD_ACCESS_FAULT     5u
#define CAUSE_STORE_ADDR_MISALIGNED 6u
#define CAUSE_STORE_ACCESS_FAULT    7u
#define CAUSE_ECALL_U               8u
#define CAUSE_ECALL_S               9u
#define CAUSE_ECALL_M               11u

/* Interrupt causes (with MSB set in mcause) */
#define CAUSE_IRQ_BIT               0x80000000u
#define CAUSE_MTI                   7u

/* Standard CSR addresses */
#define CSR_USTATUS     0x000u
#define CSR_SSTATUS     0x100u
#define CSR_SIE         0x104u
#define CSR_STVEC       0x105u
#define CSR_SCOUNTEREN  0x106u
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
#define CSR_MSTATUSH    0x310u
#define CSR_MSCRATCH    0x340u
#define CSR_MEPC        0x341u
#define CSR_MCAUSE      0x342u
#define CSR_MTVAL       0x343u
#define CSR_MIP         0x344u

#define CSR_MCYCLE      0xB00u
#define CSR_MINSTRET    0xB02u
#define CSR_MCYCLEH     0xB80u
#define CSR_MINSTRETH   0xB82u

#define CSR_CYCLE       0xC00u
#define CSR_TIME        0xC01u
#define CSR_INSTRET     0xC02u
#define CSR_CYCLEH      0xC80u
#define CSR_TIMEH       0xC81u
#define CSR_INSTRETH    0xC82u

#define CSR_MVENDORID   0xF11u
#define CSR_MARCHID     0xF12u
#define CSR_MIMPID      0xF13u
#define CSR_MHARTID     0xF14u

static inline void rv32_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

/* Sign-extension helpers */
static inline int32_t sext(uint32_t val, int bits) {
    uint32_t shift = (uint32_t)(32 - bits);
    return ((int32_t)(val << shift)) >> shift;
}

static inline uint32_t imm_i(uint32_t insn) {
    return (uint32_t)sext(insn >> 20, 12);
}

static inline uint32_t imm_s(uint32_t insn) {
    uint32_t v = ((insn >> 25) << 5) | ((insn >> 7) & 0x1Fu);
    return (uint32_t)sext(v, 12);
}

static inline uint32_t imm_b(uint32_t insn) {
    uint32_t v = (((insn >> 31) & 1u) << 12) |
                 (((insn >> 7) & 1u) << 11) |
                 (((insn >> 25) & 0x3Fu) << 5) |
                 (((insn >> 8) & 0xFu) << 1);
    return (uint32_t)sext(v, 13);
}

static inline uint32_t imm_u(uint32_t insn) {
    return insn & 0xFFFFF000u;
}

static inline uint32_t imm_j(uint32_t insn) {
    uint32_t v = (((insn >> 31) & 1u) << 20) |
                 (((insn >> 12) & 0xFFu) << 12) |
                 (((insn >> 20) & 1u) << 11) |
                 (((insn >> 21) & 0x3FFu) << 1);
    return (uint32_t)sext(v, 21);
}

static inline bool uart_rx_empty(const rv32_state_t *cpu) {
    return cpu->uart_rx_head == cpu->uart_rx_tail;
}

static uint8_t uart_rx_pop(rv32_state_t *cpu) {
    if (uart_rx_empty(cpu)) {
        return 0;
    }
    uint8_t ch = cpu->uart_rx_buf[cpu->uart_rx_tail];
    cpu->uart_rx_tail = (cpu->uart_rx_tail + 1u) & (RV32_UART_RX_CAP - 1u);
    return ch;
}

static void uart_tx_emit(rv32_state_t *cpu, uint8_t ch) {
    if (cpu->uart_tx_cb) {
        cpu->uart_tx_cb(cpu->uart_tx_userdata, ch);
    }
    uint32_t next_head = (cpu->uart_tx_head + 1u) & (RV32_UART_TX_CAP - 1u);
    if (next_head != cpu->uart_tx_tail) {
        cpu->uart_tx_buf[cpu->uart_tx_head] = ch;
        cpu->uart_tx_head = next_head;
    }
}

static void update_timer_irq(rv32_state_t *cpu) {
    if (cpu->timer_enabled && cpu->mtime >= cpu->mtimecmp) {
        cpu->mip |= MIP_MTIP;
        cpu->wfi = false;
    } else {
        cpu->mip &= ~MIP_MTIP;
    }
}

static uint32_t uart_read8(rv32_state_t *cpu, uint32_t offset) {
    bool dlab = (cpu->uart_lcr & 0x80u) != 0;
    switch (offset) {
    case 0:
        return dlab ? cpu->uart_dll : uart_rx_pop(cpu);
    case 1:
        return dlab ? cpu->uart_dlm : cpu->uart_ier;
    case 2:
        /* IIR: bit 0 = 1 means no interrupt pending; 0x04 = RX data available */
        if (!uart_rx_empty(cpu) && (cpu->uart_ier & 0x01u)) {
            return 0x04u;
        }
        return 0x01u;
    case 3:
        return cpu->uart_lcr;
    case 4:
        return cpu->uart_mcr;
    case 5:
        /* LSR: bit 5 (THRE) | bit 6 (TEMT) always ready; bit 0 (DR) if RX non-empty */
        return 0x60u | (uart_rx_empty(cpu) ? 0x00u : 0x01u);
    case 6:
        return 0x00u; /* MSR */
    case 7:
        return cpu->uart_scr;
    default:
        return 0x00u;
    }
}

static void uart_write8(rv32_state_t *cpu, uint32_t offset, uint8_t val) {
    bool dlab = (cpu->uart_lcr & 0x80u) != 0;
    switch (offset) {
    case 0:
        if (dlab) {
            cpu->uart_dll = val;
        } else {
            uart_tx_emit(cpu, val);
        }
        break;
    case 1:
        if (dlab) {
            cpu->uart_dlm = val;
        } else {
            cpu->uart_ier = val;
        }
        break;
    case 2:
        cpu->uart_fcr = val;
        if (val & 0x02u) {
            cpu->uart_rx_head = 0;
            cpu->uart_rx_tail = 0;
        }
        break;
    case 3:
        cpu->uart_lcr = val;
        break;
    case 4:
        cpu->uart_mcr = val;
        break;
    case 7:
        cpu->uart_scr = val;
        break;
    default:
        break;
    }
}

static bool bus_read32(rv32_state_t *cpu, uint32_t addr, uint32_t *out, uint32_t size) {
    uint32_t ram_off = addr - cpu->ram_base;
    if (ram_off < cpu->ram_size && size <= cpu->ram_size - ram_off) {
        const uint8_t *p = cpu->ram + ram_off;
        if (size == 4) {
            *out = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                   ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        } else if (size == 2) {
            *out = (uint32_t)p[0] | ((uint32_t)p[1] << 8);
        } else {
            *out = (uint32_t)p[0];
        }
        return true;
    }

    if (addr >= RV32_UART_BASE && addr < RV32_UART_BASE + RV32_UART_SIZE) {
        *out = uart_read8(cpu, addr - RV32_UART_BASE);
        return true;
    }

    if (addr >= RV32_CLINT_BASE && addr < RV32_CLINT_BASE + RV32_CLINT_SIZE) {
        uint32_t off = addr - RV32_CLINT_BASE;
        switch (off) {
        case 0x4000u:
            *out = (uint32_t)(cpu->mtimecmp & 0xFFFFFFFFu);
            return true;
        case 0x4004u:
            *out = (uint32_t)(cpu->mtimecmp >> 32);
            return true;
        case 0xBFF8u:
            *out = (uint32_t)(cpu->mtime & 0xFFFFFFFFu);
            return true;
        case 0xBFFCu:
            *out = (uint32_t)(cpu->mtime >> 32);
            return true;
        default:
            *out = 0;
            return true;
        }
    }

    if (addr >= RV32_SYSCON_BASE && addr < RV32_SYSCON_BASE + RV32_SYSCON_SIZE) {
        *out = 0;
        return true;
    }

    return false;
}

static bool bus_write32(rv32_state_t *cpu, uint32_t addr, uint32_t val, uint32_t size) {
    uint32_t ram_off = addr - cpu->ram_base;
    if (ram_off < cpu->ram_size && size <= cpu->ram_size - ram_off) {
        uint8_t *p = cpu->ram + ram_off;
        if (size == 4) {
            p[0] = (uint8_t)(val & 0xFFu);
            p[1] = (uint8_t)((val >> 8) & 0xFFu);
            p[2] = (uint8_t)((val >> 16) & 0xFFu);
            p[3] = (uint8_t)((val >> 24) & 0xFFu);
        } else if (size == 2) {
            p[0] = (uint8_t)(val & 0xFFu);
            p[1] = (uint8_t)((val >> 8) & 0xFFu);
        } else {
            p[0] = (uint8_t)(val & 0xFFu);
        }
        /* Invalidate LR/SC reservation on overlapping store */
        if (cpu->reservation_valid) {
            uint32_t r = cpu->reservation_addr;
            if (addr < r + 4u && addr + size > r) {
                cpu->reservation_valid = false;
            }
        }
        return true;
    }

    if (addr >= RV32_UART_BASE && addr < RV32_UART_BASE + RV32_UART_SIZE) {
        uart_write8(cpu, addr - RV32_UART_BASE, (uint8_t)(val & 0xFFu));
        return true;
    }

    if (addr >= RV32_CLINT_BASE && addr < RV32_CLINT_BASE + RV32_CLINT_SIZE) {
        uint32_t off = addr - RV32_CLINT_BASE;
        switch (off) {
        case 0x4000u:
            cpu->mtimecmp = (cpu->mtimecmp & 0xFFFFFFFF00000000ull) | (uint64_t)val;
            cpu->timer_enabled = true;
            update_timer_irq(cpu);
            return true;
        case 0x4004u:
            cpu->mtimecmp = (cpu->mtimecmp & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
            cpu->timer_enabled = true;
            update_timer_irq(cpu);
            return true;
        case 0xBFF8u:
            cpu->mtime = (cpu->mtime & 0xFFFFFFFF00000000ull) | (uint64_t)val;
            update_timer_irq(cpu);
            return true;
        case 0xBFFCu:
            cpu->mtime = (cpu->mtime & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
            update_timer_irq(cpu);
            return true;
        default:
            return true;
        }
    }

    if (addr >= RV32_SYSCON_BASE && addr < RV32_SYSCON_BASE + RV32_SYSCON_SIZE) {
        if (val == RV32_SYSCON_POWEROFF) {
            cpu->status = RV32_STATUS_POWEROFF;
        } else if (val == RV32_SYSCON_REBOOT) {
            cpu->status = RV32_STATUS_REBOOT;
        }
        return true;
    }

    return false;
}

static bool csr_read(const rv32_state_t *cpu, uint32_t csr, uint32_t *out) {
    switch (csr) {
    case CSR_MSTATUS:    *out = cpu->mstatus; return true;
    case CSR_MSTATUSH:   *out = 0; return true;
    case CSR_MISA:       *out = RV32_MISA_VALUE; return true;
    case CSR_MEDELEG:    *out = cpu->medeleg; return true;
    case CSR_MIDELEG:    *out = cpu->mideleg; return true;
    case CSR_MIE:        *out = cpu->mie; return true;
    case CSR_MTVEC:      *out = cpu->mtvec; return true;
    case CSR_MCOUNTEREN: *out = cpu->mcounteren; return true;
    case CSR_MSCRATCH:   *out = cpu->mscratch; return true;
    case CSR_MEPC:       *out = cpu->mepc; return true;
    case CSR_MCAUSE:     *out = cpu->mcause; return true;
    case CSR_MTVAL:      *out = cpu->mtval; return true;
    case CSR_MIP:        *out = cpu->mip; return true;

    case CSR_SSTATUS:    *out = cpu->mstatus & 0x000DE133u; return true;
    case CSR_SIE:        *out = cpu->mie & cpu->mideleg; return true;
    case CSR_STVEC:      *out = cpu->stvec; return true;
    case CSR_SSCRATCH:   *out = cpu->sscratch; return true;
    case CSR_SEPC:       *out = cpu->sepc; return true;
    case CSR_SCAUSE:     *out = cpu->scause; return true;
    case CSR_STVAL:      *out = cpu->stval; return true;
    case CSR_SIP:        *out = cpu->mip & cpu->mideleg; return true;
    case CSR_SATP:       *out = cpu->satp; return true;

    case CSR_MCYCLE:
    case CSR_CYCLE:      *out = (uint32_t)(cpu->cycle & 0xFFFFFFFFu); return true;
    case CSR_MCYCLEH:
    case CSR_CYCLEH:     *out = (uint32_t)(cpu->cycle >> 32); return true;
    case CSR_TIME:       *out = (uint32_t)(cpu->mtime & 0xFFFFFFFFu); return true;
    case CSR_TIMEH:      *out = (uint32_t)(cpu->mtime >> 32); return true;
    case CSR_MINSTRET:
    case CSR_INSTRET:    *out = (uint32_t)(cpu->instret & 0xFFFFFFFFu); return true;
    case CSR_MINSTRETH:
    case CSR_INSTRETH:   *out = (uint32_t)(cpu->instret >> 32); return true;

    case CSR_MVENDORID:  *out = 0xFF0FF0FFu; return true;
    case CSR_MARCHID:    *out = 0; return true;
    case CSR_MIMPID:     *out = 1; return true;
    case CSR_MHARTID:    *out = 0; return true;
    case CSR_USTATUS:
    case CSR_SCOUNTEREN: *out = 0; return true;
    default:
        return false;
    }
}

static bool csr_write(rv32_state_t *cpu, uint32_t csr, uint32_t val) {
    switch (csr) {
    case CSR_MSTATUS:    cpu->mstatus = val; return true;
    case CSR_MSTATUSH:   return true;
    case CSR_MISA:       return true; /* Read-only in this implementation */
    case CSR_MEDELEG:    cpu->medeleg = val; return true;
    case CSR_MIDELEG:    cpu->mideleg = val; return true;
    case CSR_MIE:        cpu->mie = val; return true;
    case CSR_MTVEC:      cpu->mtvec = val; return true;
    case CSR_MCOUNTEREN: cpu->mcounteren = val; return true;
    case CSR_MSCRATCH:   cpu->mscratch = val; return true;
    case CSR_MEPC:       cpu->mepc = val & ~3u; return true;
    case CSR_MCAUSE:     cpu->mcause = val; return true;
    case CSR_MTVAL:      cpu->mtval = val; return true;
    case CSR_MIP:
        /* Software may clear/set MSIP; MTIP is driven by CLINT */
        cpu->mip = (cpu->mip & MIP_MTIP) | (val & ~MIP_MTIP);
        return true;

    case CSR_SSTATUS:
        cpu->mstatus = (cpu->mstatus & ~0x000DE133u) | (val & 0x000DE133u);
        return true;
    case CSR_SIE:
        cpu->mie = (cpu->mie & ~cpu->mideleg) | (val & cpu->mideleg);
        return true;
    case CSR_STVEC:      cpu->stvec = val; return true;
    case CSR_SSCRATCH:   cpu->sscratch = val; return true;
    case CSR_SEPC:       cpu->sepc = val & ~3u; return true;
    case CSR_SCAUSE:     cpu->scause = val; return true;
    case CSR_STVAL:      cpu->stval = val; return true;
    case CSR_SIP:        return true;
    case CSR_SATP:       cpu->satp = val; return true;

    case CSR_MCYCLE:
        cpu->cycle = (cpu->cycle & 0xFFFFFFFF00000000ull) | (uint64_t)val;
        return true;
    case CSR_MCYCLEH:
        cpu->cycle = (cpu->cycle & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
        return true;
    case CSR_MINSTRET:
        cpu->instret = (cpu->instret & 0xFFFFFFFF00000000ull) | (uint64_t)val;
        return true;
    case CSR_MINSTRETH:
        cpu->instret = (cpu->instret & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
        return true;
    case CSR_SCOUNTEREN:
    case CSR_USTATUS:
        return true;
    default:
        return false;
    }
}

static void take_trap(rv32_state_t *cpu, uint32_t cause, uint32_t tval, uint32_t epc) {
    bool is_irq = (cause & CAUSE_IRQ_BIT) != 0;
    uint32_t code = cause & 0x7FFFFFFFu;

    cpu->wfi = false;
    cpu->mepc = epc;
    cpu->mcause = cause;
    cpu->mtval = tval;

    /* Save MIE -> MPIE, clear MIE, save current priv -> MPP, enter M-mode */
    uint32_t mstatus = cpu->mstatus;
    uint32_t mie_bit = (mstatus & MSTATUS_MIE) ? 1u : 0u;
    mstatus &= ~(MSTATUS_MIE | MSTATUS_MPIE | MSTATUS_MPP_MASK);
    if (mie_bit) {
        mstatus |= MSTATUS_MPIE;
    }
    mstatus |= (cpu->priv & 3u) << MSTATUS_MPP_SHFT;
    cpu->mstatus = mstatus;
    cpu->priv = RV32_PRIV_M;

    uint32_t base = cpu->mtvec & ~3u;
    uint32_t mode = cpu->mtvec & 3u;
    if (base == 0) {
        /* No trap vector installed: surface as host fault for visibility */
        cpu->status = RV32_STATUS_FAULT;
        cpu->fault_pc = epc;
        cpu->fault_cause = cause;
        cpu->fault_tval = tval;
        cpu->pc = epc;
        return;
    }

    if (is_irq && mode == 1u) {
        cpu->pc = base + (code << 2);
    } else {
        cpu->pc = base;
    }
}

void rv32_init(rv32_state_t *cpu, uint8_t *ram, uint32_t ram_size, uint32_t ram_base) {
    rv32_memzero(cpu, sizeof(*cpu));
    cpu->ram = ram;
    cpu->ram_size = ram_size;
    cpu->ram_base = ram_base;
    rv32_reset(cpu, ram_base, 0);
}

void rv32_reset(rv32_state_t *cpu, uint32_t start_pc, uint32_t dtb_addr) {
    uint8_t *ram = cpu->ram;
    uint32_t ram_size = cpu->ram_size;
    uint32_t ram_base = cpu->ram_base;
    rv32_uart_tx_cb cb = cpu->uart_tx_cb;
    void *ud = cpu->uart_tx_userdata;

    rv32_memzero(cpu, sizeof(*cpu));

    cpu->ram = ram;
    cpu->ram_size = ram_size;
    cpu->ram_base = ram_base;
    cpu->uart_tx_cb = cb;
    cpu->uart_tx_userdata = ud;

    cpu->pc = start_pc;
    cpu->priv = RV32_PRIV_M;
    /* Standard RV32 Linux boot protocol: a0 = hartid (0), a1 = dtb address */
    cpu->regs[10] = 0;
    cpu->regs[11] = dtb_addr;
    /* MPP = M-mode by default */
    cpu->mstatus = (RV32_PRIV_M << MSTATUS_MPP_SHFT);
    cpu->status = RV32_STATUS_OK;
}

void rv32_set_uart_tx_callback(rv32_state_t *cpu, rv32_uart_tx_cb cb, void *userdata) {
    cpu->uart_tx_cb = cb;
    cpu->uart_tx_userdata = userdata;
}

bool rv32_uart_push_rx(rv32_state_t *cpu, uint8_t ch) {
    uint32_t next_head = (cpu->uart_rx_head + 1u) & (RV32_UART_RX_CAP - 1u);
    if (next_head == cpu->uart_rx_tail) {
        return false;
    }
    cpu->uart_rx_buf[cpu->uart_rx_head] = ch;
    cpu->uart_rx_head = next_head;
    cpu->wfi = false;
    return true;
}

uint32_t rv32_uart_pop_tx(rv32_state_t *cpu, uint8_t *out, uint32_t max_len) {
    uint32_t count = 0;
    while (count < max_len && cpu->uart_tx_tail != cpu->uart_tx_head) {
        out[count++] = cpu->uart_tx_buf[cpu->uart_tx_tail];
        cpu->uart_tx_tail = (cpu->uart_tx_tail + 1u) & (RV32_UART_TX_CAP - 1u);
    }
    return count;
}

uint32_t rv32_uart_tx_available(const rv32_state_t *cpu) {
    return (cpu->uart_tx_head - cpu->uart_tx_tail) & (RV32_UART_TX_CAP - 1u);
}

void rv32_advance_timer(rv32_state_t *cpu, uint64_t elapsed_ticks) {
    cpu->mtime += elapsed_ticks;
    update_timer_irq(cpu);
}

bool rv32_load_bytes(rv32_state_t *cpu, uint32_t addr, const uint8_t *data, uint32_t len) {
    uint32_t off = addr - cpu->ram_base;
    if (off > cpu->ram_size || len > cpu->ram_size - off) {
        return false;
    }
    for (uint32_t i = 0; i < len; ++i) {
        cpu->ram[off + i] = data[i];
    }
    return true;
}

static bool exec_m_ext(uint32_t funct3, uint32_t a, uint32_t b, uint32_t *res) {
    int32_t sa = (int32_t)a;
    int32_t sb = (int32_t)b;
    switch (funct3) {
    case 0: /* MUL */
        *res = a * b;
        return true;
    case 1: /* MULH (signed x signed) */
        *res = (uint32_t)(((int64_t)sa * (int64_t)sb) >> 32);
        return true;
    case 2: /* MULHSU (signed x unsigned) */
        *res = (uint32_t)(((int64_t)sa * (int64_t)(uint64_t)b) >> 32);
        return true;
    case 3: /* MULHU (unsigned x unsigned) */
        *res = (uint32_t)(((uint64_t)a * (uint64_t)b) >> 32);
        return true;
    case 4: /* DIV */
        if (b == 0) {
            *res = 0xFFFFFFFFu;
        } else if (sa == (int32_t)0x80000000u && sb == -1) {
            *res = 0x80000000u;
        } else {
            *res = (uint32_t)(sa / sb);
        }
        return true;
    case 5: /* DIVU */
        *res = (b == 0) ? 0xFFFFFFFFu : (a / b);
        return true;
    case 6: /* REM */
        if (b == 0) {
            *res = a;
        } else if (sa == (int32_t)0x80000000u && sb == -1) {
            *res = 0;
        } else {
            *res = (uint32_t)(sa % sb);
        }
        return true;
    case 7: /* REMU */
        *res = (b == 0) ? a : (a % b);
        return true;
    default:
        return false;
    }
}

rv32_status_t rv32_run(rv32_state_t *cpu, uint32_t max_instructions) {
    if (cpu->status == RV32_STATUS_POWEROFF ||
        cpu->status == RV32_STATUS_REBOOT ||
        cpu->status == RV32_STATUS_FAULT) {
        return cpu->status;
    }

    cpu->status = RV32_STATUS_OK;

    for (uint32_t step = 0; step < max_instructions; ++step) {
        /* Deliver pending enabled machine timer interrupt */
        uint32_t pending = cpu->mip & cpu->mie;
        if (pending) {
            cpu->wfi = false;
            if ((cpu->mstatus & MSTATUS_MIE) && (pending & MIP_MTIP)) {
                take_trap(cpu, CAUSE_IRQ_BIT | CAUSE_MTI, 0, cpu->pc);
                if (cpu->status != RV32_STATUS_OK) {
                    return cpu->status;
                }
                continue;
            }
        }

        if (cpu->wfi) {
            cpu->status = RV32_STATUS_WFI;
            return RV32_STATUS_WFI;
        }

        uint32_t pc = cpu->pc;
        if (pc & 3u) {
            take_trap(cpu, CAUSE_INSTR_ADDR_MISALIGNED, pc, pc);
            if (cpu->status != RV32_STATUS_OK) {
                return cpu->status;
            }
            continue;
        }

        uint32_t insn = 0;
        if (!bus_read32(cpu, pc, &insn, 4)) {
            take_trap(cpu, CAUSE_INSTR_ACCESS_FAULT, pc, pc);
            if (cpu->status != RV32_STATUS_OK) {
                return cpu->status;
            }
            continue;
        }

        cpu->cycle++;
        cpu->instret++;

        uint32_t opcode = insn & 0x7Fu;
        uint32_t rd     = (insn >> 7) & 0x1Fu;
        uint32_t funct3 = (insn >> 12) & 0x7u;
        uint32_t rs1    = (insn >> 15) & 0x1Fu;
        uint32_t rs2    = (insn >> 20) & 0x1Fu;
        uint32_t funct7 = (insn >> 25) & 0x7Fu;
        uint32_t next_pc = pc + 4u;

        uint32_t rv1 = cpu->regs[rs1];
        uint32_t rv2 = cpu->regs[rs2];
        uint32_t rval = 0;
        bool write_rd = false;

        switch (opcode) {
        case 0x37u: /* LUI */
            rval = imm_u(insn);
            write_rd = true;
            break;

        case 0x17u: /* AUIPC */
            rval = pc + imm_u(insn);
            write_rd = true;
            break;

        case 0x6Fu: { /* JAL */
            uint32_t target = pc + imm_j(insn);
            if (target & 3u) {
                take_trap(cpu, CAUSE_INSTR_ADDR_MISALIGNED, target, pc);
                goto end_insn;
            }
            rval = next_pc;
            write_rd = true;
            next_pc = target;
            break;
        }

        case 0x67u: { /* JALR */
            if (funct3 != 0) {
                take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            uint32_t target = (rv1 + imm_i(insn)) & ~1u;
            if (target & 3u) {
                take_trap(cpu, CAUSE_INSTR_ADDR_MISALIGNED, target, pc);
                goto end_insn;
            }
            rval = next_pc;
            write_rd = true;
            next_pc = target;
            break;
        }

        case 0x63u: { /* BRANCH */
            bool take = false;
            switch (funct3) {
            case 0: take = (rv1 == rv2); break;                           /* BEQ */
            case 1: take = (rv1 != rv2); break;                           /* BNE */
            case 4: take = ((int32_t)rv1 < (int32_t)rv2); break;          /* BLT */
            case 5: take = ((int32_t)rv1 >= (int32_t)rv2); break;         /* BGE */
            case 6: take = (rv1 < rv2); break;                            /* BLTU */
            case 7: take = (rv1 >= rv2); break;                           /* BGEU */
            default:
                take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            if (take) {
                uint32_t target = pc + imm_b(insn);
                if (target & 3u) {
                    take_trap(cpu, CAUSE_INSTR_ADDR_MISALIGNED, target, pc);
                    goto end_insn;
                }
                next_pc = target;
            }
            break;
        }

        case 0x03u: { /* LOAD */
            uint32_t addr = rv1 + imm_i(insn);
            uint32_t val = 0;
            uint32_t sz = 0;
            switch (funct3) {
            case 0: sz = 1; break; /* LB */
            case 1: sz = 2; break; /* LH */
            case 2: sz = 4; break; /* LW */
            case 4: sz = 1; break; /* LBU */
            case 5: sz = 2; break; /* LHU */
            default:
                take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            if (!bus_read32(cpu, addr, &val, sz)) {
                take_trap(cpu, CAUSE_LOAD_ACCESS_FAULT, addr, pc);
                goto end_insn;
            }
            if (funct3 == 0) {
                rval = (uint32_t)(int32_t)(int8_t)(val & 0xFFu);
            } else if (funct3 == 1) {
                rval = (uint32_t)(int32_t)(int16_t)(val & 0xFFFFu);
            } else {
                rval = val;
            }
            write_rd = true;
            break;
        }

        case 0x23u: { /* STORE */
            uint32_t addr = rv1 + imm_s(insn);
            uint32_t sz = 0;
            switch (funct3) {
            case 0: sz = 1; break; /* SB */
            case 1: sz = 2; break; /* SH */
            case 2: sz = 4; break; /* SW */
            default:
                take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            if (!bus_write32(cpu, addr, rv2, sz)) {
                take_trap(cpu, CAUSE_STORE_ACCESS_FAULT, addr, pc);
                goto end_insn;
            }
            break;
        }

        case 0x13u: { /* OP-IMM */
            uint32_t imm = imm_i(insn);
            uint32_t shamt = insn >> 20;
            switch (funct3) {
            case 0: rval = rv1 + imm; break;                                   /* ADDI */
            case 2: rval = ((int32_t)rv1 < (int32_t)imm) ? 1u : 0u; break;     /* SLTI */
            case 3: rval = (rv1 < imm) ? 1u : 0u; break;                       /* SLTIU */
            case 4: rval = rv1 ^ imm; break;                                   /* XORI */
            case 6: rval = rv1 | imm; break;                                   /* ORI */
            case 7: rval = rv1 & imm; break;                                   /* ANDI */
            case 1: /* SLLI */
                if ((shamt & ~0x1Fu) != 0) {
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
                rval = rv1 << (shamt & 0x1Fu);
                break;
            case 5: /* SRLI / SRAI */
                if (funct7 == 0x00u) {
                    rval = rv1 >> (shamt & 0x1Fu);
                } else if (funct7 == 0x20u) {
                    rval = (uint32_t)((int32_t)rv1 >> (shamt & 0x1Fu));
                } else {
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
                break;
            }
            write_rd = true;
            break;
        }

        case 0x33u: { /* OP (RV32I + RV32M) */
            if (funct7 == 0x01u) {
                if (!exec_m_ext(funct3, rv1, rv2, &rval)) {
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
                write_rd = true;
                break;
            }
            switch (funct3) {
            case 0:
                if (funct7 == 0x00u) rval = rv1 + rv2;                         /* ADD */
                else if (funct7 == 0x20u) rval = rv1 - rv2;                    /* SUB */
                else { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                break;
            case 1:
                if (funct7 != 0x00u) { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = rv1 << (rv2 & 0x1Fu);                                   /* SLL */
                break;
            case 2:
                if (funct7 != 0x00u) { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = ((int32_t)rv1 < (int32_t)rv2) ? 1u : 0u;                /* SLT */
                break;
            case 3:
                if (funct7 != 0x00u) { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = (rv1 < rv2) ? 1u : 0u;                                  /* SLTU */
                break;
            case 4:
                if (funct7 != 0x00u) { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = rv1 ^ rv2;                                              /* XOR */
                break;
            case 5:
                if (funct7 == 0x00u) rval = rv1 >> (rv2 & 0x1Fu);              /* SRL */
                else if (funct7 == 0x20u) rval = (uint32_t)((int32_t)rv1 >> (rv2 & 0x1Fu)); /* SRA */
                else { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                break;
            case 6:
                if (funct7 != 0x00u) { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = rv1 | rv2;                                              /* OR */
                break;
            case 7:
                if (funct7 != 0x00u) { take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc); goto end_insn; }
                rval = rv1 & rv2;                                              /* AND */
                break;
            }
            write_rd = true;
            break;
        }

        case 0x0Fu: /* FENCE / FENCE.I (no-op in single-hart interpreter) */
            break;

        case 0x2Fu: { /* AMO (RV32A) */
            if (funct3 != 2u) {
                take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            uint32_t funct5 = funct7 >> 2;
            uint32_t addr = rv1;
            if (addr & 3u) {
                take_trap(cpu, CAUSE_STORE_ADDR_MISALIGNED, addr, pc);
                goto end_insn;
            }

            if (funct5 == 0x02u) { /* LR.W */
                uint32_t old = 0;
                if (!bus_read32(cpu, addr, &old, 4)) {
                    take_trap(cpu, CAUSE_LOAD_ACCESS_FAULT, addr, pc);
                    goto end_insn;
                }
                cpu->reservation_addr = addr;
                cpu->reservation_valid = true;
                rval = old;
                write_rd = true;
                break;
            }
            if (funct5 == 0x03u) { /* SC.W */
                if (cpu->reservation_valid && cpu->reservation_addr == addr) {
                    if (!bus_write32(cpu, addr, rv2, 4)) {
                        take_trap(cpu, CAUSE_STORE_ACCESS_FAULT, addr, pc);
                        goto end_insn;
                    }
                    rval = 0u; /* Success */
                } else {
                    rval = 1u; /* Failure */
                }
                cpu->reservation_valid = false;
                write_rd = true;
                break;
            }

            uint32_t old = 0;
            if (!bus_read32(cpu, addr, &old, 4)) {
                take_trap(cpu, CAUSE_STORE_ACCESS_FAULT, addr, pc);
                goto end_insn;
            }
            uint32_t nw = old;
            switch (funct5) {
            case 0x01u: nw = rv2; break;                                                /* AMOSWAP */
            case 0x00u: nw = old + rv2; break;                                          /* AMOADD */
            case 0x04u: nw = old ^ rv2; break;                                          /* AMOXOR */
            case 0x0Cu: nw = old & rv2; break;                                          /* AMOAND */
            case 0x08u: nw = old | rv2; break;                                          /* AMOOR */
            case 0x10u: nw = ((int32_t)old < (int32_t)rv2) ? old : rv2; break;          /* AMOMIN */
            case 0x14u: nw = ((int32_t)old > (int32_t)rv2) ? old : rv2; break;          /* AMOMAX */
            case 0x18u: nw = (old < rv2) ? old : rv2; break;                            /* AMOMINU */
            case 0x1Cu: nw = (old > rv2) ? old : rv2; break;                            /* AMOMAXU */
            default:
                take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                goto end_insn;
            }
            if (!bus_write32(cpu, addr, nw, 4)) {
                take_trap(cpu, CAUSE_STORE_ACCESS_FAULT, addr, pc);
                goto end_insn;
            }
            rval = old;
            write_rd = true;
            break;
        }

        case 0x73u: { /* SYSTEM + Zicsr */
            if (funct3 == 0) {
                switch (insn) {
                case 0x00000073u: { /* ECALL */
                    uint32_t cause = (cpu->priv == RV32_PRIV_U) ? CAUSE_ECALL_U :
                                     (cpu->priv == RV32_PRIV_S) ? CAUSE_ECALL_S : CAUSE_ECALL_M;
                    take_trap(cpu, cause, 0, pc);
                    goto end_insn;
                }
                case 0x00100073u: /* EBREAK */
                    take_trap(cpu, CAUSE_BREAKPOINT, pc, pc);
                    goto end_insn;
                case 0x30200073u: { /* MRET */
                    uint32_t mstatus = cpu->mstatus;
                    uint32_t mpp = (mstatus & MSTATUS_MPP_MASK) >> MSTATUS_MPP_SHFT;
                    uint32_t mpie = (mstatus & MSTATUS_MPIE) ? 1u : 0u;
                    mstatus &= ~(MSTATUS_MIE | MSTATUS_MPP_MASK);
                    if (mpie) {
                        mstatus |= MSTATUS_MIE;
                    }
                    mstatus |= MSTATUS_MPIE;
                    cpu->mstatus = mstatus;
                    cpu->priv = mpp;
                    next_pc = cpu->mepc;
                    break;
                }
                case 0x10500073u: /* WFI */
                    cpu->pc = next_pc;
                    cpu->wfi = true;
                    cpu->status = RV32_STATUS_WFI;
                    return RV32_STATUS_WFI;
                default:
                    if ((insn & 0xFE007FFFu) == 0x12000073u) {
                        /* SFENCE.VMA: no-op until MMU is enabled */
                        break;
                    }
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
            } else {
                uint32_t csr = insn >> 20;
                uint32_t src = (funct3 & 4u) ? rs1 : rv1;
                uint32_t old = 0;
                if (!csr_read(cpu, csr, &old)) {
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
                bool do_write = true;
                uint32_t nw = old;
                switch (funct3 & 3u) {
                case 1: /* CSRRW / CSRRWI */
                    nw = src;
                    break;
                case 2: /* CSRRS / CSRRSI */
                    nw = old | src;
                    do_write = (rs1 != 0);
                    break;
                case 3: /* CSRRC / CSRRCI */
                    nw = old & ~src;
                    do_write = (rs1 != 0);
                    break;
                default:
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
                if (do_write && !csr_write(cpu, csr, nw)) {
                    take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
                    goto end_insn;
                }
                rval = old;
                write_rd = true;
            }
            break;
        }

        default:
            take_trap(cpu, CAUSE_ILLEGAL_INSTR, insn, pc);
            goto end_insn;
        }

        if (write_rd && rd != 0) {
            cpu->regs[rd] = rval;
        }
        cpu->pc = next_pc;

    end_insn:
        cpu->regs[0] = 0;
        if (cpu->status != RV32_STATUS_OK) {
            return cpu->status;
        }
    }

    return cpu->status;
}
