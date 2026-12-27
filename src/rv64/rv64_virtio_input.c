#include "rv64.h"

/* Virtio-MMIO v2 registers */
#define VIRTIO_MMIO_MAGIC_VALUE         0x000u
#define VIRTIO_MMIO_VERSION             0x004u
#define VIRTIO_MMIO_DEVICE_ID           0x008u
#define VIRTIO_MMIO_VENDOR_ID           0x00Cu
#define VIRTIO_MMIO_DEVICE_FEATURES     0x010u
#define VIRTIO_MMIO_DEVICE_FEATURES_SEL 0x014u
#define VIRTIO_MMIO_DRIVER_FEATURES     0x020u
#define VIRTIO_MMIO_DRIVER_FEATURES_SEL 0x024u
#define VIRTIO_MMIO_QUEUE_SEL           0x030u
#define VIRTIO_MMIO_QUEUE_NUM_MAX       0x034u
#define VIRTIO_MMIO_QUEUE_NUM           0x038u
#define VIRTIO_MMIO_QUEUE_READY         0x044u
#define VIRTIO_MMIO_QUEUE_NOTIFY        0x050u
#define VIRTIO_MMIO_INTERRUPT_STATUS    0x060u
#define VIRTIO_MMIO_INTERRUPT_ACK       0x064u
#define VIRTIO_MMIO_STATUS              0x070u
#define VIRTIO_MMIO_QUEUE_DESC_LOW      0x080u
#define VIRTIO_MMIO_QUEUE_DESC_HIGH     0x084u
#define VIRTIO_MMIO_QUEUE_DRIVER_LOW    0x090u
#define VIRTIO_MMIO_QUEUE_DRIVER_HIGH   0x094u
#define VIRTIO_MMIO_QUEUE_DEVICE_LOW    0x0A0u
#define VIRTIO_MMIO_QUEUE_DEVICE_HIGH   0x0A4u
#define VIRTIO_MMIO_CONFIG_GENERATION   0x0FCu
#define VIRTIO_MMIO_CONFIG              0x100u

/* Virtio-input constants (OASIS Virtio 1.2 §5.8) */
#define VIRTIO_MAGIC            0x74726976u
#define VIRTIO_DEV_INPUT        18u
#define VIRTIO_VENDOR_QEMU      0x554D4551u
#define VIRTIO_F_VERSION_1_HI   (1u << 0)

#define VIRTIO_INPUT_CFG_UNSET      0x00u
#define VIRTIO_INPUT_CFG_ID_NAME    0x01u
#define VIRTIO_INPUT_CFG_ID_SERIAL  0x02u
#define VIRTIO_INPUT_CFG_ID_DEVIDS  0x03u
#define VIRTIO_INPUT_CFG_PROP_BITS  0x10u
#define VIRTIO_INPUT_CFG_EV_BITS    0x11u
#define VIRTIO_INPUT_CFG_ABS_INFO   0x12u

#define EV_KEY 0x01u
#define EV_REL 0x02u
#define EV_ABS 0x03u

#define VIRTQ_DESC_F_WRITE 2u

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static inline void wr_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void set_bit_u8(uint8_t *bits, uint32_t bit) {
    bits[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
}

void rv64_virtio_input_reset(rv64_state_t *cpu, uint32_t slot) {
    if (slot >= RV64_MAX_VIRTIO_INPUT) return;
    rv64_virtio_input_t *in = &cpu->input[slot];
    bool attached = in->attached;
    bool is_tablet = in->is_tablet;
    rv64_memzero(in, sizeof(*in));
    in->attached = attached;
    in->is_tablet = is_tablet;
    rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_INPUT0 + slot, false);
}

void rv64_virtio_input_reset_all(rv64_state_t *cpu) {
    for (uint32_t i = 0; i < RV64_MAX_VIRTIO_INPUT; ++i) {
        rv64_virtio_input_reset(cpu, i);
    }
}

void rv64_attach_input(rv64_state_t *cpu, uint32_t slot, bool is_tablet) {
    if (slot >= RV64_MAX_VIRTIO_INPUT) return;
    cpu->input[slot].attached = true;
    cpu->input[slot].is_tablet = is_tablet;
}

static void virtio_input_push_used(rv64_state_t *cpu, rv64_virtio_queue_t *q,
                                   uint16_t head, uint32_t written) {
    uint8_t *used_hdr = rv64_ram_ptr(cpu, q->queue_device, 4);
    if (!used_hdr || q->queue_num == 0) return;
    uint16_t used_idx = rd_le16(used_hdr + 2);
    uint32_t rslot = (uint32_t)(used_idx % q->queue_num);
    uint8_t *elem = rv64_ram_ptr(cpu, q->queue_device + 4ull + (uint64_t)rslot * 8ull, 8);
    if (!elem) return;
    wr_le32(elem + 0, (uint32_t)head);
    wr_le32(elem + 4, written);
    wr_le16(used_hdr + 2, (uint16_t)(used_idx + 1u));
}

bool rv64_input_push_event(rv64_state_t *cpu, uint32_t slot, uint16_t type, uint16_t code, uint32_t value) {
    if (slot >= RV64_MAX_VIRTIO_INPUT) return false;
    rv64_virtio_input_t *in = &cpu->input[slot];
    rv64_virtio_queue_t *q = &in->queues[0]; /* eventq */
    if (!in->attached || !q->queue_ready || q->queue_num == 0) return false;

    const uint8_t *avail_hdr = rv64_ram_ptr(cpu, q->queue_driver, 4);
    if (!avail_hdr) return false;
    uint16_t avail_idx = rd_le16(avail_hdr + 2);
    if (q->last_avail_idx == avail_idx) return false;

    uint32_t rslot = (uint32_t)(q->last_avail_idx % q->queue_num);
    const uint8_t *ring_ent = rv64_ram_ptr(cpu, q->queue_driver + 4ull + (uint64_t)rslot * 2ull, 2);
    if (!ring_ent) return false;
    uint16_t head = rd_le16(ring_ent);
    if (head >= q->queue_num) return false;

    const uint8_t *dp = rv64_ram_ptr(cpu, q->queue_desc + (uint64_t)head * 16ull, 16);
    if (!dp) return false;
    uint64_t addr = rd_le64(dp + 0);
    uint32_t dlen = rd_le32(dp + 8);
    uint16_t flags = rd_le16(dp + 12);
    if (!(flags & VIRTQ_DESC_F_WRITE) || dlen < 8u) return false;

    uint8_t *dst = rv64_ram_ptr(cpu, addr, 8);
    if (!dst) return false;
    wr_le16(dst + 0, type);
    wr_le16(dst + 2, code);
    wr_le32(dst + 4, value);

    q->last_avail_idx++;
    virtio_input_push_used(cpu, q, head, 8u);
    in->interrupt_status |= 1u;
    rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_INPUT0 + slot, true);
    return true;
}

static void virtio_input_notify_statusq(rv64_state_t *cpu, uint32_t slot) {
    rv64_virtio_input_t *in = &cpu->input[slot];
    rv64_virtio_queue_t *q = &in->queues[1]; /* statusq (LED feedback) */
    if (!in->attached || !q->queue_ready || q->queue_num == 0) return;

    const uint8_t *avail_hdr = rv64_ram_ptr(cpu, q->queue_driver, 4);
    if (!avail_hdr) return;
    uint16_t avail_idx = rd_le16(avail_hdr + 2);
    bool processed = false;
    while (q->last_avail_idx != avail_idx) {
        uint32_t rslot = (uint32_t)(q->last_avail_idx % q->queue_num);
        const uint8_t *ring_ent = rv64_ram_ptr(cpu, q->queue_driver + 4ull + (uint64_t)rslot * 2ull, 2);
        if (!ring_ent) break;
        uint16_t head = rd_le16(ring_ent);
        q->last_avail_idx++;
        virtio_input_push_used(cpu, q, head, 0u);
        processed = true;
    }
    if (processed) {
        in->interrupt_status |= 1u;
        rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_INPUT0 + slot, true);
    }
}

static uint32_t fill_input_cfg(const rv64_virtio_input_t *in, uint8_t out[136]) {
    rv64_memzero(out, 136);
    out[0] = in->cfg_select;
    out[1] = in->cfg_subsel;
    uint8_t sz = 0;
    uint8_t *p = out + 8;

    switch (in->cfg_select) {
    case VIRTIO_INPUT_CFG_ID_NAME: {
        const char *name = in->is_tablet ? "rv64emu Tablet" : "rv64emu Keyboard";
        while (name[sz] && sz < 127) { p[sz] = (uint8_t)name[sz]; sz++; }
        break;
    }
    case VIRTIO_INPUT_CFG_ID_SERIAL: {
        const char *ser = in->is_tablet ? "rv64emu-tablet" : "rv64emu-kbd";
        while (ser[sz] && sz < 127) { p[sz] = (uint8_t)ser[sz]; sz++; }
        break;
    }
    case VIRTIO_INPUT_CFG_ID_DEVIDS:
        wr_le16(p + 0, 0x0006u); /* BUS_VIRTUAL */
        wr_le16(p + 2, 0x0627u);
        wr_le16(p + 4, in->is_tablet ? 0x0002u : 0x0001u);
        wr_le16(p + 6, 0x0001u);
        sz = 8;
        break;
    case VIRTIO_INPUT_CFG_PROP_BITS:
        if (in->is_tablet) {
            p[0] = 0x02u; /* INPUT_PROP_DIRECT */
            sz = 1;
        }
        break;
    case VIRTIO_INPUT_CFG_EV_BITS:
        if (!in->is_tablet) {
            if (in->cfg_subsel == EV_KEY) {
                /* Expose standard US PC keyboard scancodes 1..127 */
                for (uint32_t k = 1; k <= 127; ++k) set_bit_u8(p, k);
                sz = 16;
            }
        } else {
            if (in->cfg_subsel == EV_KEY) {
                set_bit_u8(p, 0x110u); /* BTN_LEFT */
                set_bit_u8(p, 0x111u); /* BTN_RIGHT */
                set_bit_u8(p, 0x112u); /* BTN_MIDDLE */
                sz = 35;
            } else if (in->cfg_subsel == EV_REL) {
                set_bit_u8(p, 8u); /* REL_WHEEL */
                sz = 2;
            } else if (in->cfg_subsel == EV_ABS) {
                set_bit_u8(p, 0u); /* ABS_X */
                set_bit_u8(p, 1u); /* ABS_Y */
                sz = 1;
            }
        }
        break;
    case VIRTIO_INPUT_CFG_ABS_INFO:
        if (in->is_tablet && (in->cfg_subsel == 0u || in->cfg_subsel == 1u)) {
            wr_le32(p + 0, 0u);      /* min */
            wr_le32(p + 4, 32767u);  /* max */
            wr_le32(p + 8, 0u);      /* fuzz */
            wr_le32(p + 12, 0u);     /* flat */
            wr_le32(p + 16, 0u);     /* res */
            sz = 20;
        }
        break;
    default:
        break;
    }

    out[2] = sz;
    return (uint32_t)sz;
}

uint32_t rv64_virtio_input_read(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size) {
    if (slot >= RV64_MAX_VIRTIO_INPUT) return 0;
    const rv64_virtio_input_t *in = &cpu->input[slot];
    if (!in->attached) return 0;

    if (offset >= VIRTIO_MMIO_CONFIG && offset < VIRTIO_MMIO_CONFIG + 136u) {
        uint8_t cfg[136];
        fill_input_cfg(in, cfg);
        uint32_t off = offset - VIRTIO_MMIO_CONFIG;
        uint32_t v = 0;
        for (uint32_t i = 0; i < size && off + i < sizeof(cfg); ++i) {
            v |= ((uint32_t)cfg[off + i]) << (i * 8u);
        }
        return v;
    }

    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:       return VIRTIO_MAGIC;
    case VIRTIO_MMIO_VERSION:           return 2u;
    case VIRTIO_MMIO_DEVICE_ID:         return VIRTIO_DEV_INPUT;
    case VIRTIO_MMIO_VENDOR_ID:         return VIRTIO_VENDOR_QEMU;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        return (in->device_features_sel == 1u) ? VIRTIO_F_VERSION_1_HI : 0u;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return (in->queue_sel < 2u) ? RV64_INPUT_QUEUE_MAX : 0u;
    case VIRTIO_MMIO_QUEUE_READY:
        return (in->queue_sel < 2u) ? in->queues[in->queue_sel].queue_ready : 0u;
    case VIRTIO_MMIO_INTERRUPT_STATUS:
        return in->interrupt_status;
    case VIRTIO_MMIO_STATUS:
        return in->status;
    case VIRTIO_MMIO_CONFIG_GENERATION:
        return in->config_gen;
    default:
        return 0;
    }
}

void rv64_virtio_input_write(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size, uint32_t val) {
    if (slot >= RV64_MAX_VIRTIO_INPUT) return;
    rv64_virtio_input_t *in = &cpu->input[slot];
    if (!in->attached) return;

    if (offset >= VIRTIO_MMIO_CONFIG && offset < VIRTIO_MMIO_CONFIG + 2u) {
        uint32_t off = offset - VIRTIO_MMIO_CONFIG;
        for (uint32_t i = 0; i < size && off + i < 2u; ++i) {
            uint8_t byte = (uint8_t)((val >> (i * 8u)) & 0xFFu);
            if (off + i == 0u) in->cfg_select = byte;
            else in->cfg_subsel = byte;
        }
        return;
    }

    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        in->device_features_sel = val;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (in->driver_features_sel < 2u) in->driver_features[in->driver_features_sel] = val;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        in->driver_features_sel = val;
        break;
    case VIRTIO_MMIO_QUEUE_SEL:
        in->queue_sel = val;
        break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (in->queue_sel < 2u) {
            in->queues[in->queue_sel].queue_num = (val <= RV64_INPUT_QUEUE_MAX) ? val : RV64_INPUT_QUEUE_MAX;
        }
        break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (in->queue_sel < 2u) {
            in->queues[in->queue_sel].queue_ready = val & 1u;
            if (!in->queues[in->queue_sel].queue_ready) {
                in->queues[in->queue_sel].last_avail_idx = 0;
            }
        }
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        if (val == 1u) {
            virtio_input_notify_statusq(cpu, slot);
        }
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK:
        in->interrupt_status &= ~val;
        if (in->interrupt_status == 0) {
            rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_INPUT0 + slot, false);
        }
        break;
    case VIRTIO_MMIO_STATUS:
        if (val == 0) {
            rv64_virtio_input_reset(cpu, slot);
        } else {
            in->status = val;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
        if (in->queue_sel < 2u) in->queues[in->queue_sel].queue_desc = (in->queues[in->queue_sel].queue_desc & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
        if (in->queue_sel < 2u) in->queues[in->queue_sel].queue_desc = (in->queues[in->queue_sel].queue_desc & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW:
        if (in->queue_sel < 2u) in->queues[in->queue_sel].queue_driver = (in->queues[in->queue_sel].queue_driver & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH:
        if (in->queue_sel < 2u) in->queues[in->queue_sel].queue_driver = (in->queues[in->queue_sel].queue_driver & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW:
        if (in->queue_sel < 2u) in->queues[in->queue_sel].queue_device = (in->queues[in->queue_sel].queue_device & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH:
        if (in->queue_sel < 2u) in->queues[in->queue_sel].queue_device = (in->queues[in->queue_sel].queue_device & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    default:
        break;
    }
}
