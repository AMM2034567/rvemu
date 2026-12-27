#include "rv64.h"

uint8_t *rv64_ram_ptr(rv64_state_t *cpu, uint64_t paddr, uint64_t len) {
    if (paddr < cpu->ram_base) return NULL;
    uint64_t off = paddr - cpu->ram_base;
    if (off >= cpu->ram_size || len > cpu->ram_size - off) return NULL;
    return cpu->ram + off;
}

static void update_clint_irqs(rv64_state_t *cpu) {
    if (cpu->msip & 1u) {
        cpu->mip |= RV64_MIP_MSIP;
        cpu->wfi = false;
    } else {
        cpu->mip &= ~RV64_MIP_MSIP;
    }

    if (cpu->timer_enabled && cpu->mtime >= cpu->mtimecmp) {
        cpu->mip |= RV64_MIP_MTIP;
        cpu->wfi = false;
    } else {
        cpu->mip &= ~RV64_MIP_MTIP;
    }

    if (cpu->use_builtin_sbi) {
        if (cpu->sbi_timer_enabled && cpu->mtime >= cpu->sbi_mtimecmp) {
            cpu->mip |= RV64_MIP_STIP;
            cpu->wfi = false;
        } else {
            cpu->mip &= ~RV64_MIP_STIP;
        }
    }
}

bool rv64_phys_read(rv64_state_t *cpu, uint64_t paddr, uint32_t size, uint64_t *out) {
    uint8_t *rp = rv64_ram_ptr(cpu, paddr, size);
    if (RV64_LIKELY(rp != NULL)) {
        *out = rv64_ld_le(rp, size);
        return true;
    }

    if (paddr >= RV64_UART_BASE && paddr < RV64_UART_BASE + RV64_UART_SIZE) {
        *out = rv64_uart_read(cpu, (uint32_t)(paddr - RV64_UART_BASE));
        return true;
    }

    if (paddr >= RV64_VIRTIO_BLK_BASE &&
        paddr < RV64_VIRTIO_BLK_BASE + RV64_MAX_VIRTIO_BLK * RV64_VIRTIO_BLK_SIZE) {
        uint64_t rel = paddr - RV64_VIRTIO_BLK_BASE;
        uint32_t slot = (uint32_t)(rel / RV64_VIRTIO_BLK_SIZE);
        uint32_t off = (uint32_t)(rel % RV64_VIRTIO_BLK_SIZE);
        *out = rv64_virtio_blk_read(cpu, slot, off, size);
        return true;
    }

    if (paddr >= RV64_VIRTIO_NET_BASE && paddr < RV64_VIRTIO_NET_BASE + RV64_VIRTIO_NET_SIZE) {
        *out = rv64_virtio_net_read(cpu, (uint32_t)(paddr - RV64_VIRTIO_NET_BASE), size);
        return true;
    }

    if (paddr >= RV64_VIRTIO_INPUT_BASE &&
        paddr < RV64_VIRTIO_INPUT_BASE + RV64_MAX_VIRTIO_INPUT * RV64_VIRTIO_INPUT_SIZE) {
        uint64_t rel = paddr - RV64_VIRTIO_INPUT_BASE;
        uint32_t slot = (uint32_t)(rel / RV64_VIRTIO_INPUT_SIZE);
        uint32_t off = (uint32_t)(rel % RV64_VIRTIO_INPUT_SIZE);
        *out = rv64_virtio_input_read(cpu, slot, off, size);
        return true;
    }

    if (paddr >= RV64_PLIC_BASE && paddr < RV64_PLIC_BASE + RV64_PLIC_SIZE) {
        *out = rv64_plic_read(cpu, (uint32_t)(paddr - RV64_PLIC_BASE));
        return true;
    }

    if (paddr >= RV64_CLINT_BASE && paddr < RV64_CLINT_BASE + RV64_CLINT_SIZE) {
        uint32_t off = (uint32_t)(paddr - RV64_CLINT_BASE);
        if (off == 0x0000u) { *out = cpu->msip; return true; }
        if (off == 0x4000u) {
            *out = (size == 8) ? cpu->mtimecmp : (cpu->mtimecmp & 0xFFFFFFFFull);
            return true;
        }
        if (off == 0x4004u) { *out = cpu->mtimecmp >> 32; return true; }
        if (off == 0xBFF8u) {
            *out = (size == 8) ? cpu->mtime : (cpu->mtime & 0xFFFFFFFFull);
            return true;
        }
        if (off == 0xBFFCu) { *out = cpu->mtime >> 32; return true; }
        *out = 0;
        return true;
    }

    if (paddr >= RV64_SYSCON_BASE && paddr < RV64_SYSCON_BASE + RV64_SYSCON_SIZE) {
        *out = 0;
        return true;
    }

    if (cpu->fb && paddr >= RV64_FB_BASE && paddr < RV64_FB_BASE + cpu->fb_size) {
        uint64_t off = paddr - RV64_FB_BASE;
        if (size <= cpu->fb_size - off) {
            *out = rv64_ld_le(cpu->fb + off, size);
            return true;
        }
    }

    return false;
}

bool rv64_phys_write(rv64_state_t *cpu, uint64_t paddr, uint32_t size, uint64_t val) {
    uint8_t *rp = rv64_ram_ptr(cpu, paddr, size);
    if (RV64_LIKELY(rp != NULL)) {
        rv64_st_le(rp, size, val);
        if (RV64_UNLIKELY(cpu->reservation_valid)) {
            uint64_t r = cpu->reservation_addr;
            if (paddr < r + 8u && paddr + size > r) {
                cpu->reservation_valid = false;
            }
        }
        return true;
    }

    if (paddr >= RV64_UART_BASE && paddr < RV64_UART_BASE + RV64_UART_SIZE) {
        rv64_uart_write(cpu, (uint32_t)(paddr - RV64_UART_BASE), (uint8_t)(val & 0xFFu));
        return true;
    }

    if (paddr >= RV64_VIRTIO_BLK_BASE &&
        paddr < RV64_VIRTIO_BLK_BASE + RV64_MAX_VIRTIO_BLK * RV64_VIRTIO_BLK_SIZE) {
        uint64_t rel = paddr - RV64_VIRTIO_BLK_BASE;
        uint32_t slot = (uint32_t)(rel / RV64_VIRTIO_BLK_SIZE);
        uint32_t off = (uint32_t)(rel % RV64_VIRTIO_BLK_SIZE);
        rv64_virtio_blk_write(cpu, slot, off, size, (uint32_t)(val & 0xFFFFFFFFu));
        return true;
    }

    if (paddr >= RV64_VIRTIO_NET_BASE && paddr < RV64_VIRTIO_NET_BASE + RV64_VIRTIO_NET_SIZE) {
        rv64_virtio_net_write(cpu, (uint32_t)(paddr - RV64_VIRTIO_NET_BASE), size, (uint32_t)(val & 0xFFFFFFFFu));
        return true;
    }

    if (paddr >= RV64_VIRTIO_INPUT_BASE &&
        paddr < RV64_VIRTIO_INPUT_BASE + RV64_MAX_VIRTIO_INPUT * RV64_VIRTIO_INPUT_SIZE) {
        uint64_t rel = paddr - RV64_VIRTIO_INPUT_BASE;
        uint32_t slot = (uint32_t)(rel / RV64_VIRTIO_INPUT_SIZE);
        uint32_t off = (uint32_t)(rel % RV64_VIRTIO_INPUT_SIZE);
        rv64_virtio_input_write(cpu, slot, off, size, (uint32_t)(val & 0xFFFFFFFFu));
        return true;
    }

    if (paddr >= RV64_PLIC_BASE && paddr < RV64_PLIC_BASE + RV64_PLIC_SIZE) {
        rv64_plic_write(cpu, (uint32_t)(paddr - RV64_PLIC_BASE), (uint32_t)(val & 0xFFFFFFFFu));
        return true;
    }

    if (paddr >= RV64_CLINT_BASE && paddr < RV64_CLINT_BASE + RV64_CLINT_SIZE) {
        uint32_t off = (uint32_t)(paddr - RV64_CLINT_BASE);
        if (off == 0x0000u) {
            cpu->msip = (uint32_t)(val & 1u);
            update_clint_irqs(cpu);
            return true;
        }
        if (off == 0x4000u) {
            if (size == 8) {
                cpu->mtimecmp = val;
            } else {
                cpu->mtimecmp = (cpu->mtimecmp & 0xFFFFFFFF00000000ull) | (val & 0xFFFFFFFFull);
            }
            cpu->timer_enabled = true;
            update_clint_irqs(cpu);
            return true;
        }
        if (off == 0x4004u) {
            cpu->mtimecmp = (cpu->mtimecmp & 0x00000000FFFFFFFFull) | ((val & 0xFFFFFFFFull) << 32);
            cpu->timer_enabled = true;
            update_clint_irqs(cpu);
            return true;
        }
        if (off == 0xBFF8u) {
            if (size == 8) {
                cpu->mtime = val;
            } else {
                cpu->mtime = (cpu->mtime & 0xFFFFFFFF00000000ull) | (val & 0xFFFFFFFFull);
            }
            update_clint_irqs(cpu);
            return true;
        }
        if (off == 0xBFFCu) {
            cpu->mtime = (cpu->mtime & 0x00000000FFFFFFFFull) | ((val & 0xFFFFFFFFull) << 32);
            update_clint_irqs(cpu);
            return true;
        }
        return true;
    }

    if (paddr >= RV64_SYSCON_BASE && paddr < RV64_SYSCON_BASE + RV64_SYSCON_SIZE) {
        if ((val & 0xFFFFu) == RV64_SYSCON_POWEROFF) {
            cpu->status = RV64_STATUS_POWEROFF;
        } else if ((val & 0xFFFFu) == RV64_SYSCON_REBOOT) {
            cpu->status = RV64_STATUS_REBOOT;
        }
        return true;
    }

    if (cpu->fb && paddr >= RV64_FB_BASE && paddr < RV64_FB_BASE + cpu->fb_size) {
        uint64_t off = paddr - RV64_FB_BASE;
        if (size <= cpu->fb_size - off) {
            rv64_st_le(cpu->fb + off, size, val);
            cpu->fb_dirty = true;
            return true;
        }
    }

    return false;
}
