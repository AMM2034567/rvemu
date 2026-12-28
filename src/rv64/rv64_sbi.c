#include "rv64.h"

/* SBI standard error codes */
#define SBI_SUCCESS               0ll
#define SBI_ERR_NOT_SUPPORTED    -2ll
#define SBI_ERR_INVALID_PARAM    -3ll

/* SBI Extension IDs */
#define SBI_EXT_SET_TIMER_LEGACY  0x00u
#define SBI_EXT_CONSOLE_PUTCHAR   0x01u
#define SBI_EXT_CONSOLE_GETCHAR   0x02u
#define SBI_EXT_CLEAR_IPI_LEGACY  0x03u
#define SBI_EXT_SEND_IPI_LEGACY   0x04u
#define SBI_EXT_SFENCE_VMA_LEG    0x06u
#define SBI_EXT_SHUTDOWN_LEGACY   0x08u

#define SBI_EXT_BASE              0x10u
#define SBI_EXT_TIME              0x54494D45u
#define SBI_EXT_IPI               0x735049u
#define SBI_EXT_RFENCE            0x52464E43u
#define SBI_EXT_HSM               0x48534Du
#define SBI_EXT_SRST              0x53525354u

void rv64_sbi_handle_ecall(rv64_state_t *cpu) {
    uint64_t eid = cpu->regs[17]; /* a7 */
    uint64_t fid = cpu->regs[16]; /* a6 */
    uint64_t a0  = cpu->regs[10];

    int64_t err = SBI_SUCCESS;
    uint64_t val = 0;

    switch (eid) {
    /* Legacy v0.1 calls */
    case SBI_EXT_SET_TIMER_LEGACY:
        cpu->sbi_mtimecmp = a0;
        cpu->sbi_timer_enabled = true;
        cpu->mip &= ~RV64_MIP_STIP;
        break;
    case SBI_EXT_CONSOLE_PUTCHAR:
        rv64_uart_write(cpu, 0, (uint8_t)(a0 & 0xFFu));
        break;
    case SBI_EXT_CONSOLE_GETCHAR: {
        uint32_t lsr = rv64_uart_read(cpu, 5);
        if (lsr & 1u) {
            cpu->regs[10] = rv64_uart_read(cpu, 0);
        } else {
            cpu->regs[10] = (uint64_t)-1ll;
        }
        cpu->pc += 4u;
        return;
    }
    case SBI_EXT_CLEAR_IPI_LEGACY:
        cpu->mip &= ~RV64_MIP_SSIP;
        break;
    case SBI_EXT_SEND_IPI_LEGACY:
        cpu->mip |= RV64_MIP_SSIP;
        cpu->wfi = false;
        break;
    case SBI_EXT_SFENCE_VMA_LEG:
        rv64_tlb_flush_all(cpu);
        break;
    case SBI_EXT_SHUTDOWN_LEGACY:
        cpu->status = RV64_STATUS_POWEROFF;
        break;

    /* Base Extension (v0.2+) */
    case SBI_EXT_BASE:
        switch (fid) {
        case 0: val = (1ull << 24) | 0ull; break; /* SBI spec v1.0 */
        case 1: val = 0x52563634ull; break;       /* Impl ID */
        case 2: val = 1ull; break;                /* Impl version */
        case 3: /* Probe extension */
            switch (a0) {
            case SBI_EXT_BASE:
            case SBI_EXT_TIME:
            case SBI_EXT_IPI:
            case SBI_EXT_RFENCE:
            case SBI_EXT_HSM:
            case SBI_EXT_SRST:
            case SBI_EXT_SET_TIMER_LEGACY:
            case SBI_EXT_CONSOLE_PUTCHAR:
            case SBI_EXT_CONSOLE_GETCHAR:
            case SBI_EXT_SHUTDOWN_LEGACY:
                val = 1ull;
                break;
            default:
                val = 0ull;
                break;
            }
            break;
        case 4: val = 0xFF0FF0FFull; break; /* mvendorid */
        case 5: val = 0ull; break;          /* marchid */
        case 6: val = 1ull; break;          /* mimpid */
        default: err = SBI_ERR_NOT_SUPPORTED; break;
        }
        break;

    /* Timer Extension */
    case SBI_EXT_TIME:
        if (fid == 0) {
            cpu->sbi_mtimecmp = a0;
            cpu->sbi_timer_enabled = true;
            cpu->mip &= ~RV64_MIP_STIP;
        } else {
            err = SBI_ERR_NOT_SUPPORTED;
        }
        break;

    /* IPI Extension (single hart) */
    case SBI_EXT_IPI:
        if (fid == 0) {
            uint64_t mask = a0;
            uint64_t base = cpu->regs[11]; /* a1 */
            if (base == (uint64_t)-1ll || (base == 0ull && (mask & 1ull))) {
                cpu->mip |= RV64_MIP_SSIP;
                cpu->wfi = false;
            }
        } else {
            err = SBI_ERR_NOT_SUPPORTED;
        }
        break;

    /* Remote Fence Extension (single hart) */
    case SBI_EXT_RFENCE:
        rv64_tlb_flush_all(cpu);
        break;

    /* Hart State Management (single hart 0 = STARTED) */
    case SBI_EXT_HSM:
        if (fid == 2) { /* hart_get_status */
            if (a0 == 0) {
                val = 0ull; /* STARTED */
            } else {
                err = SBI_ERR_INVALID_PARAM;
            }
        } else {
            err = SBI_ERR_NOT_SUPPORTED;
        }
        break;

    /* System Reset Extension */
    case SBI_EXT_SRST:
        if (fid == 0) {
            if (a0 == 0) {
                cpu->status = RV64_STATUS_POWEROFF;
            } else {
                cpu->status = RV64_STATUS_REBOOT;
            }
        } else {
            err = SBI_ERR_NOT_SUPPORTED;
        }
        break;

    default:
        err = SBI_ERR_NOT_SUPPORTED;
        break;
    }

    cpu->regs[10] = (uint64_t)err;
    cpu->regs[11] = val;
    cpu->pc += 4u;
}
