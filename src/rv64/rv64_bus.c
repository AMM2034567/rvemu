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

static uint64_t rtc_now_ns(const rv64_state_t *cpu) {
    return cpu->rtc.base_ns + (cpu->mtime - cpu->rtc.start_mtime) * 100ull;
}

void rv64_rtc_set_ns(rv64_state_t *cpu, uint64_t epoch_ns) {
    cpu->rtc.enabled = true;
    cpu->rtc.base_ns = epoch_ns;
    cpu->rtc.start_mtime = cpu->mtime;
    cpu->rtc.latched_ns = epoch_ns;
    rv64_rtc_update_irq(cpu);
}

void rv64_rtc_reset(rv64_state_t *cpu) {
    bool enabled = cpu->rtc.enabled;
    uint64_t base_ns = cpu->rtc.base_ns;
    rv64_memzero(&cpu->rtc, sizeof(cpu->rtc));
    cpu->rtc.enabled = enabled;
    cpu->rtc.base_ns = base_ns;
    cpu->rtc.start_mtime = cpu->mtime;
    rv64_plic_set_irq(cpu, RV64_IRQ_RTC, false);
}

void rv64_rtc_update_irq(rv64_state_t *cpu) {
    if (!cpu->rtc.enabled) return;
    if (cpu->rtc.alarm_armed && rtc_now_ns(cpu) >= cpu->rtc.alarm_ns) {
        cpu->rtc.alarm_armed = false;
        cpu->rtc.irq_pending = true;
    }
    bool level = cpu->rtc.irq_enabled && cpu->rtc.irq_pending;
    rv64_plic_set_irq(cpu, RV64_IRQ_RTC, level);
}

static uint32_t rv64_rtc_read(rv64_state_t *cpu, uint32_t off) {
    switch (off) {
    case 0x00u: { /* TIME_LOW (latches full 64-bit ns) */
        uint64_t now = rtc_now_ns(cpu);
        cpu->rtc.latched_ns = now;
        return (uint32_t)(now & 0xFFFFFFFFull);
    }
    case 0x04u: /* TIME_HIGH */
        return (uint32_t)(cpu->rtc.latched_ns >> 32);
    case 0x08u: /* ALARM_LOW */
        return (uint32_t)(cpu->rtc.alarm_ns & 0xFFFFFFFFull);
    case 0x0Cu: /* ALARM_HIGH */
        return (uint32_t)(cpu->rtc.alarm_ns >> 32);
    case 0x10u: /* IRQ_ENABLED */
        return cpu->rtc.irq_enabled ? 1u : 0u;
    case 0x18u: /* ALARM_STATUS */
        return cpu->rtc.alarm_armed ? 1u : 0u;
    default:
        return 0u;
    }
}

static void rv64_rtc_write(rv64_state_t *cpu, uint32_t off, uint32_t val) {
    switch (off) {
    case 0x00u: /* TIME_LOW commits time_high:val */
        cpu->rtc.base_ns = (cpu->rtc.set_high << 32) | (uint64_t)val;
        cpu->rtc.start_mtime = cpu->mtime;
        cpu->rtc.latched_ns = cpu->rtc.base_ns;
        rv64_rtc_update_irq(cpu);
        break;
    case 0x04u: /* TIME_HIGH */
        cpu->rtc.set_high = (uint64_t)val;
        break;
    case 0x08u: /* ALARM_LOW arms alarm */
        cpu->rtc.alarm_ns = (cpu->rtc.alarm_ns & 0xFFFFFFFF00000000ull) | (uint64_t)val;
        cpu->rtc.alarm_armed = true;
        rv64_rtc_update_irq(cpu);
        break;
    case 0x0Cu: /* ALARM_HIGH */
        cpu->rtc.alarm_ns = (cpu->rtc.alarm_ns & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case 0x10u: /* IRQ_ENABLED */
        cpu->rtc.irq_enabled = (val & 1u) != 0;
        rv64_rtc_update_irq(cpu);
        break;
    case 0x14u: /* CLEAR_ALARM */
        cpu->rtc.alarm_armed = false;
        cpu->rtc.irq_pending = false;
        rv64_rtc_update_irq(cpu);
        break;
    case 0x1Cu: /* CLEAR_INTERRUPT */
        cpu->rtc.irq_pending = false;
        rv64_rtc_update_irq(cpu);
        break;
    default:
        break;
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

    if (paddr >= RV64_VIRTIO_GPU_BASE && paddr < RV64_VIRTIO_GPU_BASE + RV64_VIRTIO_GPU_SIZE) {
        *out = rv64_virtio_gpu_read(cpu, (uint32_t)(paddr - RV64_VIRTIO_GPU_BASE), size);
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

    if (cpu->rtc.enabled && paddr >= RV64_RTC_BASE && paddr < RV64_RTC_BASE + RV64_RTC_SIZE) {
        *out = rv64_rtc_read(cpu, (uint32_t)(paddr - RV64_RTC_BASE));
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

    if (paddr >= RV64_VIRTIO_GPU_BASE && paddr < RV64_VIRTIO_GPU_BASE + RV64_VIRTIO_GPU_SIZE) {
        rv64_virtio_gpu_write(cpu, (uint32_t)(paddr - RV64_VIRTIO_GPU_BASE), size, (uint32_t)(val & 0xFFFFFFFFu));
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

    if (cpu->rtc.enabled && paddr >= RV64_RTC_BASE && paddr < RV64_RTC_BASE + RV64_RTC_SIZE) {
        rv64_rtc_write(cpu, (uint32_t)(paddr - RV64_RTC_BASE), (uint32_t)(val & 0xFFFFFFFFu));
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
