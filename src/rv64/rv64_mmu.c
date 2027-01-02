#include "rv64.h"

/* Sv39 PTE flag bits */
#define PTE_V (1ull << 0)
#define PTE_R (1ull << 1)
#define PTE_W (1ull << 2)
#define PTE_X (1ull << 3)
#define PTE_U (1ull << 4)
#define PTE_G (1ull << 5)
#define PTE_A (1ull << 6)
#define PTE_D (1ull << 7)

#define PAGE_SHIFT 12u
#define PAGE_SIZE  4096ull
#define PAGE_MASK  (PAGE_SIZE - 1ull)

#define SATP_MODE_SHIFT 60u
#define SATP_MODE_SV39  8ull
#define SATP_PPN_MASK   ((1ull << 44) - 1ull)

static inline uint64_t page_fault_cause(rv64_access_t acc) {
    if (acc == RV64_ACC_FETCH) return RV64_CAUSE_INSTR_PAGE_FAULT;
    if (acc == RV64_ACC_LOAD)  return RV64_CAUSE_LOAD_PAGE_FAULT;
    return RV64_CAUSE_STORE_PAGE_FAULT;
}

static inline uint64_t access_fault_cause(rv64_access_t acc) {
    if (acc == RV64_ACC_FETCH) return RV64_CAUSE_INSTR_ACCESS;
    if (acc == RV64_ACC_LOAD)  return RV64_CAUSE_LOAD_ACCESS;
    return RV64_CAUSE_STORE_ACCESS;
}

void rv64_tlb_flush_all(rv64_state_t *cpu) {
#ifdef RV64_PROFILE
    cpu->prof.tlb_flush_all++;
#endif
    cpu->tlb_gen++;
    cpu->icache_gen++;
    cpu->u_icache_gen++;
    cpu->jit_k_gen++;
    if (cpu->jit_k_gen == 0u) cpu->jit_k_gen = 1u;
    cpu->last_ipage_gen = 0;
    if (RV64_UNLIKELY(cpu->tlb_gen == 0u)) {
        cpu->tlb_gen = 1u;
        for (uint32_t i = 0; i < RV64_TLB_SIZE; ++i) {
            cpu->i_tlb[i].gen = 0;
            cpu->r_tlb[i].gen = 0;
            cpu->w_tlb[i].gen = 0;
        }
    }
    if (RV64_UNLIKELY(cpu->icache_gen == 0u || cpu->u_icache_gen == 0u)) {
        cpu->icache_gen = 1u;
        cpu->u_icache_gen = 1u;
        if (cpu->dcache) {
            for (uint32_t i = 0; i < RV64_DCACHE_SIZE; ++i) cpu->dcache[i].gen = 0;
        }
    }
}

/* Flush TLBs and dcache for ASID-specific SFENCE.VMA while keeping global kernel JIT blocks */
void rv64_tlb_flush_asid(rv64_state_t *cpu) {
#ifdef RV64_PROFILE
    cpu->prof.tlb_flush_all++;
#endif
    cpu->tlb_gen++;
    cpu->icache_gen++;
    cpu->u_icache_gen++;
    cpu->last_ipage_gen = 0;
    if (RV64_UNLIKELY(cpu->tlb_gen == 0u)) {
        cpu->tlb_gen = 1u;
        for (uint32_t i = 0; i < RV64_TLB_SIZE; ++i) {
            cpu->i_tlb[i].gen = 0;
            cpu->r_tlb[i].gen = 0;
            cpu->w_tlb[i].gen = 0;
        }
    }
    if (RV64_UNLIKELY(cpu->icache_gen == 0u || cpu->u_icache_gen == 0u)) {
        cpu->icache_gen = 1u;
        cpu->u_icache_gen = 1u;
        if (cpu->dcache) {
            for (uint32_t i = 0; i < RV64_DCACHE_SIZE; ++i) cpu->dcache[i].gen = 0;
        }
    }
}

/* Flush TLBs and user dcache on satp switch while keeping kernel (S) dcache hot */
void rv64_tlb_flush_satp(rv64_state_t *cpu) {
#ifdef RV64_PROFILE
    cpu->prof.tlb_flush_all++;
#endif
    cpu->tlb_gen++;
    cpu->u_icache_gen++;
    cpu->last_ipage_gen = 0;
    if (RV64_UNLIKELY(cpu->tlb_gen == 0u)) {
        cpu->tlb_gen = 1u;
        for (uint32_t i = 0; i < RV64_TLB_SIZE; ++i) {
            cpu->i_tlb[i].gen = 0;
            cpu->r_tlb[i].gen = 0;
            cpu->w_tlb[i].gen = 0;
        }
    }
    if (RV64_UNLIKELY(cpu->u_icache_gen == 0u)) {
        cpu->icache_gen = 1u;
        cpu->u_icache_gen = 1u;
        if (cpu->dcache) {
            for (uint32_t i = 0; i < RV64_DCACHE_SIZE; ++i) cpu->dcache[i].gen = 0;
        }
    }
}

void rv64_tlb_flush_vaddr(rv64_state_t *cpu, uint64_t vaddr) {
#ifdef RV64_PROFILE
    cpu->prof.tlb_flush_vaddr++;
#endif
    uint64_t vpn = vaddr >> PAGE_SHIFT;
    uint32_t idx = (uint32_t)(vpn & RV64_TLB_MASK);
    uint32_t gen = cpu->tlb_gen;
    if (cpu->i_tlb[idx].gen == gen && cpu->i_tlb[idx].vpn == vpn) {
#ifdef RV64_PROFILE
        cpu->prof.tlb_flush_vaddr_icache++;
#endif
        cpu->i_tlb[idx].gen = 0;
        cpu->last_ipage_gen = 0;
        cpu->jit_flush_vaddr_seq++;
        cpu->jit_last_flush_vpn = vpn;
        if (cpu->dcache) {
            uint64_t base = vpn << PAGE_SHIFT;
            uint32_t start = (uint32_t)((base >> 1u) & RV64_DCACHE_MASK);
            for (uint32_t k = 0; k < (PAGE_SIZE / 2u); ++k) {
                uint32_t di = (start + k) & RV64_DCACHE_MASK;
                if ((cpu->dcache[di].tag >> PAGE_SHIFT) == vpn) {
                    cpu->dcache[di].gen = 0;
                }
            }
        }
    }
    if (cpu->r_tlb[idx].gen == gen && cpu->r_tlb[idx].vpn == vpn) {
        cpu->r_tlb[idx].gen = 0;
    }
    if (cpu->w_tlb[idx].gen == gen && cpu->w_tlb[idx].vpn == vpn) {
        cpu->w_tlb[idx].gen = 0;
    }
}

static inline uint32_t effective_priv(const rv64_state_t *cpu, rv64_access_t acc) {
    if (acc != RV64_ACC_FETCH && (cpu->mstatus & RV64_MSTATUS_MPRV)) {
        return (uint32_t)((cpu->mstatus & RV64_MSTATUS_MPP_MASK) >> RV64_MSTATUS_MPP_SHFT);
    }
    return cpu->priv;
}

void rv64_update_mmu_perm(rv64_state_t *cpu) {
    uint64_t mode = cpu->satp >> SATP_MODE_SHIFT;
    if (mode != SATP_MODE_SV39) {
        cpu->i_tlb_perm = 0u;
        cpu->d_tlb_perm = 0u;
        return;
    }
    uint32_t ipriv = cpu->priv;
    cpu->i_tlb_perm = (ipriv == RV64_PRIV_U) ? RV64_TLB_PERM_U :
                      (ipriv == RV64_PRIV_S) ? RV64_TLB_PERM_S : 0u;
    uint32_t dpriv = effective_priv(cpu, RV64_ACC_LOAD);
    if (dpriv == RV64_PRIV_U) {
        cpu->d_tlb_perm = RV64_TLB_PERM_U;
    } else if (dpriv == RV64_PRIV_S) {
        bool sum = (cpu->mstatus & RV64_MSTATUS_SUM) != 0;
        bool mxr = (cpu->mstatus & RV64_MSTATUS_MXR) != 0;
        if (sum) cpu->d_tlb_perm = mxr ? RV64_TLB_PERM_S_SUMMX : RV64_TLB_PERM_S_SUM;
        else     cpu->d_tlb_perm = mxr ? RV64_TLB_PERM_S_MXR   : RV64_TLB_PERM_S;
    } else {
        cpu->d_tlb_perm = 0u;
    }
}

static inline void tlb_fill(rv64_state_t *cpu, rv64_access_t acc, uint64_t vpn,
                            uint64_t pa_page, uint32_t perm) {
    uint8_t *hp = rv64_ram_ptr(cpu, pa_page, PAGE_SIZE);
    if (!hp) return; /* Do not cache MMIO pages */
    rv64_tlb_entry_t *tbl = (acc == RV64_ACC_FETCH) ? cpu->i_tlb :
                            (acc == RV64_ACC_LOAD)  ? cpu->r_tlb : cpu->w_tlb;
    uint32_t idx = (uint32_t)(vpn & RV64_TLB_MASK);
    tbl[idx].vpn = vpn;
    tbl[idx].paddr = pa_page;
    tbl[idx].host_ptr = hp;
    tbl[idx].gen = cpu->tlb_gen;
    tbl[idx].perm = perm;
}

bool rv64_translate(rv64_state_t *cpu, uint64_t vaddr, rv64_access_t acc,
                    uint64_t *paddr_out, uint64_t *cause_out) {
    uint32_t eff_priv = effective_priv(cpu, acc);
    uint64_t mode = cpu->satp >> SATP_MODE_SHIFT;

    /* Bare mode or M-mode (without MPRV lowering privilege) */
    if (eff_priv == RV64_PRIV_M || mode == 0) {
        *paddr_out = vaddr;
        return true;
    }

#ifdef RV64_PROFILE
    if (acc == RV64_ACC_FETCH) cpu->prof.pt_walks_fetch++;
    else if (acc == RV64_ACC_LOAD) cpu->prof.pt_walks_load++;
    else cpu->prof.pt_walks_store++;
#endif

    if (mode != SATP_MODE_SV39) {
        *cause_out = page_fault_cause(acc);
        return false;
    }

    /* Check Sv39 canonical address: bits [63:39] must equal sign-extension of bit 38 */
    uint64_t top = vaddr >> 38;
    if (top != 0ull && top != 0x3FFFFFFull) {
        *cause_out = page_fault_cause(acc);
        return false;
    }

    uint64_t pt_base = (cpu->satp & SATP_PPN_MASK) << PAGE_SHIFT;
    uint64_t vpns[3] = {
        (vaddr >> 12) & 0x1FFull,
        (vaddr >> 21) & 0x1FFull,
        (vaddr >> 30) & 0x1FFull
    };

    for (int level = 2; level >= 0; --level) {
        uint64_t pte_addr = pt_base + vpns[level] * 8ull;
        uint64_t pte = 0;
        if (!rv64_phys_read(cpu, pte_addr, 8, &pte)) {
            *cause_out = access_fault_cause(acc);
            return false;
        }

        if (!(pte & PTE_V) || (!(pte & PTE_R) && (pte & PTE_W))) {
            *cause_out = page_fault_cause(acc);
            return false;
        }

        /* Leaf PTE found if R or X is set */
        if ((pte & PTE_R) || (pte & PTE_X)) {
            uint64_t ppn = (pte >> 10) & SATP_PPN_MASK;
            /* Misaligned superpage check */
            if (level == 2 && (ppn & 0x3FFFFull) != 0) {
                *cause_out = page_fault_cause(acc);
                return false;
            }
            if (level == 1 && (ppn & 0x1FFull) != 0) {
                *cause_out = page_fault_cause(acc);
                return false;
            }

            /* Privilege & permission checks */
            bool is_user_page = (pte & PTE_U) != 0;
            if (eff_priv == RV64_PRIV_U && !is_user_page) {
                *cause_out = page_fault_cause(acc);
                return false;
            }
            if (eff_priv == RV64_PRIV_S && is_user_page) {
                if (acc == RV64_ACC_FETCH || !(cpu->mstatus & RV64_MSTATUS_SUM)) {
                    *cause_out = page_fault_cause(acc);
                    return false;
                }
            }

            if (acc == RV64_ACC_FETCH) {
                if (!(pte & PTE_X)) { *cause_out = page_fault_cause(acc); return false; }
            } else if (acc == RV64_ACC_LOAD) {
                bool mxr = (cpu->mstatus & RV64_MSTATUS_MXR) != 0;
                if (!(pte & PTE_R) && !(mxr && (pte & PTE_X))) {
                    *cause_out = page_fault_cause(acc);
                    return false;
                }
            } else { /* STORE */
                if (!(pte & PTE_W)) { *cause_out = page_fault_cause(acc); return false; }
            }

            /* Update A (and D for stores) bits automatically */
            uint64_t new_pte = pte | PTE_A | ((acc == RV64_ACC_STORE) ? PTE_D : 0ull);
            if (new_pte != pte) {
                if (!rv64_phys_write(cpu, pte_addr, 8, new_pte)) {
                    *cause_out = access_fault_cause(acc);
                    return false;
                }
            }

            /* Construct physical address */
            uint64_t pa = 0;
            if (level == 2) {
                pa = ((ppn & ~0x3FFFFull) << PAGE_SHIFT) | (vaddr & 0x3FFFFFFFull);
            } else if (level == 1) {
                pa = ((ppn & ~0x1FFull) << PAGE_SHIFT) | (vaddr & 0x1FFFFFull);
            } else {
                pa = (ppn << PAGE_SHIFT) | (vaddr & PAGE_MASK);
            }

            uint32_t perm = 0u;
            bool can_r = (pte & PTE_R) != 0;
            bool can_x = (pte & PTE_X) != 0;
            if (acc == RV64_ACC_FETCH) {
                perm = is_user_page ? RV64_TLB_PERM_U : RV64_TLB_PERM_S;
            } else if (acc == RV64_ACC_LOAD) {
                if (is_user_page) {
                    if (can_r) perm = RV64_TLB_PERM_U | RV64_TLB_PERM_S_SUM | RV64_TLB_PERM_S_SUMMX;
                    else if (can_x) perm = RV64_TLB_PERM_S_SUMMX;
                } else {
                    if (can_r) perm = RV64_TLB_PERM_S | RV64_TLB_PERM_S_SUM |
                                      RV64_TLB_PERM_S_MXR | RV64_TLB_PERM_S_SUMMX;
                    else if (can_x) perm = RV64_TLB_PERM_S_MXR | RV64_TLB_PERM_S_SUMMX;
                }
            } else { /* STORE */
                if (is_user_page) perm = RV64_TLB_PERM_U | RV64_TLB_PERM_S_SUM | RV64_TLB_PERM_S_SUMMX;
                else perm = RV64_TLB_PERM_S | RV64_TLB_PERM_S_SUM |
                            RV64_TLB_PERM_S_MXR | RV64_TLB_PERM_S_SUMMX;
            }

            *paddr_out = pa;
            tlb_fill(cpu, acc, vaddr >> PAGE_SHIFT, pa & ~PAGE_MASK, perm);
            return true;
        }

        /* Non-leaf pointer to next-level page table */
        pt_base = ((pte >> 10) & SATP_PPN_MASK) << PAGE_SHIFT;
    }

    *cause_out = page_fault_cause(acc);
    return false;
}

bool rv64_vfetch16(rv64_state_t *cpu, uint64_t vaddr, uint16_t *out, uint64_t *cause_out) {
    if (RV64_LIKELY((vaddr & 1ull) == 0 && (vaddr & PAGE_MASK) <= PAGE_SIZE - 2u)) {
        uint8_t *hp = rv64_tlb_lookup_fast(cpu->i_tlb, cpu->tlb_gen, cpu->i_tlb_perm, vaddr, NULL);
        if (RV64_LIKELY(hp != NULL)) {
            *out = (uint16_t)rv64_ld_le(hp, 2);
            return true;
        }
    }
    uint64_t pa = 0;
    if (!rv64_translate(cpu, vaddr, RV64_ACC_FETCH, &pa, cause_out)) {
        return false;
    }
    uint64_t v = 0;
    if (!rv64_phys_read(cpu, pa, 2, &v)) {
        *cause_out = RV64_CAUSE_INSTR_ACCESS;
        return false;
    }
    *out = (uint16_t)(v & 0xFFFFu);
    return true;
}

bool rv64_vread(rv64_state_t *cpu, uint64_t vaddr, uint32_t size, uint64_t *out, uint64_t *cause_out) {
    uint32_t off = (uint32_t)(vaddr & PAGE_MASK);
    if (RV64_LIKELY(off + size <= PAGE_SIZE)) {
        uint8_t *hp = rv64_tlb_lookup_fast(cpu->r_tlb, cpu->tlb_gen, cpu->d_tlb_perm, vaddr, NULL);
        if (RV64_LIKELY(hp != NULL)) {
            *out = rv64_ld_le(hp, size);
            return true;
        }
        uint64_t pa = 0;
        if (!rv64_translate(cpu, vaddr, RV64_ACC_LOAD, &pa, cause_out)) {
            return false;
        }
        if (!rv64_phys_read(cpu, pa, size, out)) {
            *cause_out = RV64_CAUSE_LOAD_ACCESS;
            return false;
        }
        return true;
    }

    /* Cross-page read: split byte-by-byte so both pages are checked */
    uint64_t v = 0;
    for (uint32_t i = 0; i < size; ++i) {
        uint64_t pa = 0;
        if (!rv64_translate(cpu, vaddr + i, RV64_ACC_LOAD, &pa, cause_out)) {
            return false;
        }
        uint64_t b = 0;
        if (!rv64_phys_read(cpu, pa, 1, &b)) {
            *cause_out = RV64_CAUSE_LOAD_ACCESS;
            return false;
        }
        v |= (b & 0xFFull) << (i * 8u);
    }
    *out = v;
    return true;
}

bool rv64_vwrite(rv64_state_t *cpu, uint64_t vaddr, uint32_t size, uint64_t val, uint64_t *cause_out) {
    uint32_t off = (uint32_t)(vaddr & PAGE_MASK);
    if (RV64_LIKELY(off + size <= PAGE_SIZE)) {
        uint64_t pa_page = 0;
        uint8_t *hp = rv64_tlb_lookup_fast(cpu->w_tlb, cpu->tlb_gen, cpu->d_tlb_perm, vaddr, &pa_page);
        if (RV64_LIKELY(hp != NULL)) {
            rv64_st_le(hp, size, val);
            if (RV64_UNLIKELY(cpu->reservation_valid)) {
                uint64_t pa = pa_page + off;
                uint64_t r = cpu->reservation_addr;
                if (pa < r + 8u && pa + size > r) {
                    cpu->reservation_valid = false;
                }
            }
            return true;
        }
        uint64_t pa = 0;
        if (!rv64_translate(cpu, vaddr, RV64_ACC_STORE, &pa, cause_out)) {
            return false;
        }
        if (!rv64_phys_write(cpu, pa, size, val)) {
            *cause_out = RV64_CAUSE_STORE_ACCESS;
            return false;
        }
        return true;
    }

    /* Cross-page write */
    for (uint32_t i = 0; i < size; ++i) {
        uint64_t pa = 0;
        if (!rv64_translate(cpu, vaddr + i, RV64_ACC_STORE, &pa, cause_out)) {
            return false;
        }
        if (!rv64_phys_write(cpu, pa, 1, (val >> (i * 8u)) & 0xFFu)) {
            *cause_out = RV64_CAUSE_STORE_ACCESS;
            return false;
        }
    }
    return true;
}
