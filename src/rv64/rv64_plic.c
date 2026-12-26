#include "rv64.h"

void rv64_plic_reset(rv64_state_t *cpu) {
    rv64_memzero(&cpu->plic, sizeof(cpu->plic));
    cpu->mip &= ~(RV64_MIP_MEIP | RV64_MIP_SEIP);
}

static uint32_t plic_best_irq(const rv64_state_t *cpu, uint32_t ctx) {
    uint32_t active = cpu->plic.pending & ~cpu->plic.claimed & cpu->plic.enable[ctx];
    uint32_t best_irq = 0;
    uint32_t best_prio = cpu->plic.threshold[ctx];

    for (uint32_t irq = 1; irq < RV64_PLIC_NUM_IRQS; ++irq) {
        if ((active & (1u << irq)) != 0) {
            uint32_t prio = cpu->plic.priority[irq];
            if (prio > best_prio) {
                best_prio = prio;
                best_irq = irq;
            }
        }
    }
    return best_irq;
}

void rv64_plic_update(rv64_state_t *cpu) {
    if (plic_best_irq(cpu, 0) != 0) {
        cpu->mip |= RV64_MIP_MEIP;
        cpu->wfi = false;
    } else {
        cpu->mip &= ~RV64_MIP_MEIP;
    }

    if (plic_best_irq(cpu, 1) != 0) {
        cpu->mip |= RV64_MIP_SEIP;
        cpu->wfi = false;
    } else {
        cpu->mip &= ~RV64_MIP_SEIP;
    }
}

void rv64_plic_set_irq(rv64_state_t *cpu, uint32_t irq, bool level) {
    if (irq == 0 || irq >= RV64_PLIC_NUM_IRQS) {
        return;
    }
    uint32_t bit = 1u << irq;
    if (level) {
        cpu->plic.pending |= bit;
    } else {
        cpu->plic.pending &= ~bit;
    }
    rv64_plic_update(cpu);
}

uint32_t rv64_plic_read(rv64_state_t *cpu, uint32_t offset) {
    /* Source priority registers: 0x000004 .. 0x00007C */
    if (offset >= 4u && offset < RV64_PLIC_NUM_IRQS * 4u) {
        return cpu->plic.priority[offset >> 2];
    }
    /* Pending bits (word 0): 0x001000 */
    if (offset == 0x001000u) {
        return cpu->plic.pending;
    }
    /* Enable bits: ctx 0 at 0x002000, ctx 1 at 0x002080 */
    if (offset == 0x002000u) return cpu->plic.enable[0];
    if (offset == 0x002080u) return cpu->plic.enable[1];

    /* Priority threshold & Claim: ctx 0 at 0x200000, ctx 1 at 0x201000 */
    if (offset == 0x200000u) return cpu->plic.threshold[0];
    if (offset == 0x201000u) return cpu->plic.threshold[1];

    if (offset == 0x200004u || offset == 0x201004u) {
        uint32_t ctx = (offset == 0x201004u) ? 1u : 0u;
        uint32_t irq = plic_best_irq(cpu, ctx);
        if (irq != 0) {
            cpu->plic.claimed |= (1u << irq);
            rv64_plic_update(cpu);
        }
        return irq;
    }

    return 0;
}

void rv64_plic_write(rv64_state_t *cpu, uint32_t offset, uint32_t val) {
    if (offset >= 4u && offset < RV64_PLIC_NUM_IRQS * 4u) {
        cpu->plic.priority[offset >> 2] = val & 7u;
        rv64_plic_update(cpu);
        return;
    }
    if (offset == 0x002000u) {
        cpu->plic.enable[0] = val;
        rv64_plic_update(cpu);
        return;
    }
    if (offset == 0x002080u) {
        cpu->plic.enable[1] = val;
        rv64_plic_update(cpu);
        return;
    }
    if (offset == 0x200000u) {
        cpu->plic.threshold[0] = val & 7u;
        rv64_plic_update(cpu);
        return;
    }
    if (offset == 0x201000u) {
        cpu->plic.threshold[1] = val & 7u;
        rv64_plic_update(cpu);
        return;
    }
    if (offset == 0x200004u || offset == 0x201004u) {
        /* Complete */
        if (val > 0 && val < RV64_PLIC_NUM_IRQS) {
            cpu->plic.claimed &= ~(1u << val);
            rv64_plic_update(cpu);
        }
        return;
    }
}
