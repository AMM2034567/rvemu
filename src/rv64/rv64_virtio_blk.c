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

/* Virtio constants */
#define VIRTIO_MAGIC            0x74726976u /* "virt" */
#define VIRTIO_DEV_BLK          2u
#define VIRTIO_VENDOR_QEMU      0x554D4551u
#define VIRTIO_QUEUE_MAX        128u

/* Feature bits */
#define VIRTIO_BLK_F_RO         (1u << 5)
#define VIRTIO_BLK_F_FLUSH      (1u << 9)
#define VIRTIO_F_VERSION_1_HI   (1u << 0)   /* bit 32 */

/* Virtqueue descriptor flags */
#define VIRTQ_DESC_F_NEXT       1u
#define VIRTQ_DESC_F_WRITE      2u

/* Block request types */
#define VIRTIO_BLK_T_IN         0u
#define VIRTIO_BLK_T_OUT        1u
#define VIRTIO_BLK_T_FLUSH      4u
#define VIRTIO_BLK_T_GET_ID     8u

/* Block status codes */
#define VIRTIO_BLK_S_OK         0u
#define VIRTIO_BLK_S_IOERR      1u
#define VIRTIO_BLK_S_UNSUPP     2u

static inline uint16_t rd_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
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

void rv64_virtio_blk_reset(rv64_state_t *cpu, uint32_t slot) {
    if (slot >= RV64_MAX_VIRTIO_BLK) return;
    rv64_virtio_blk_t *v = &cpu->blk[slot];
    bool attached = v->attached;
    rv64_blk_backend_t backend = v->backend;
    rv64_memzero(v, sizeof(*v));
    v->attached = attached;
    v->backend = backend;
    rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_BLK + slot, false);
}

void rv64_virtio_blk_reset_all(rv64_state_t *cpu) {
    for (uint32_t slot = 0; slot < RV64_MAX_VIRTIO_BLK; ++slot) {
        rv64_virtio_blk_reset(cpu, slot);
    }
}

static void virtio_blk_process_chain(rv64_state_t *cpu, uint32_t slot, uint16_t head) {
    rv64_virtio_blk_t *v = &cpu->blk[slot];
    if (!v->attached || v->queue_num == 0) {
        return;
    }

    uint64_t desc_base = v->queue_desc;
    uint32_t qnum = v->queue_num;
    uint32_t total_written = 0;

    /* Collect up to 64 descriptors in the chain */
    uint64_t bufs_addr[64];
    uint32_t bufs_len[64];
    uint16_t bufs_flags[64];
    uint32_t nbufs = 0;

    uint16_t idx = head;
    for (uint32_t hop = 0; hop < qnum && nbufs < 64u; ++hop) {
        if (idx >= qnum) break;
        const uint8_t *dp = rv64_ram_ptr(cpu, desc_base + (uint64_t)idx * 16ull, 16);
        if (!dp) break;
        bufs_addr[nbufs] = rd_le64(dp + 0);
        bufs_len[nbufs] = rd_le32(dp + 8);
        bufs_flags[nbufs] = rd_le16(dp + 12);
        uint16_t next = rd_le16(dp + 14);
        bool has_next = (bufs_flags[nbufs] & VIRTQ_DESC_F_NEXT) != 0;
        nbufs++;
        if (!has_next) break;
        idx = next;
    }

    if (nbufs < 2) {
        return;
    }

    /* Descriptor 0: 16-byte request header */
    const uint8_t *hdr = rv64_ram_ptr(cpu, bufs_addr[0], 16);
    if (!hdr || bufs_len[0] < 16) {
        return;
    }
    uint32_t req_type = rd_le32(hdr + 0);
    uint64_t sector = rd_le64(hdr + 8);

    /* Last descriptor: 1-byte status written by device */
    uint8_t *status_ptr = rv64_ram_ptr(cpu, bufs_addr[nbufs - 1], 1);
    if (!status_ptr || bufs_len[nbufs - 1] < 1) {
        return;
    }

    uint8_t resp_status = VIRTIO_BLK_S_OK;
    total_written = 1; /* status byte */

    if (req_type == VIRTIO_BLK_T_IN) {
        uint64_t cur_sector = sector;
        for (uint32_t i = 1; i + 1 < nbufs; ++i) {
            uint32_t len = bufs_len[i];
            if ((len & 511u) != 0) {
                resp_status = VIRTIO_BLK_S_IOERR;
                break;
            }
            uint32_t nsec = len >> 9;
            if (cur_sector + nsec > v->backend.capacity_sectors || cur_sector + nsec < cur_sector) {
                resp_status = VIRTIO_BLK_S_IOERR;
                break;
            }
            uint8_t *dst = rv64_ram_ptr(cpu, bufs_addr[i], len);
            if (!dst || !v->backend.read ||
                !v->backend.read(v->backend.userdata, cur_sector, dst, nsec)) {
                resp_status = VIRTIO_BLK_S_IOERR;
                break;
            }
            cur_sector += nsec;
            total_written += len;
        }
    } else if (req_type == VIRTIO_BLK_T_OUT) {
        if (v->backend.read_only) {
            resp_status = VIRTIO_BLK_S_IOERR;
        } else {
            uint64_t cur_sector = sector;
            for (uint32_t i = 1; i + 1 < nbufs; ++i) {
                uint32_t len = bufs_len[i];
                if ((len & 511u) != 0) {
                    resp_status = VIRTIO_BLK_S_IOERR;
                    break;
                }
                uint32_t nsec = len >> 9;
                if (cur_sector + nsec > v->backend.capacity_sectors || cur_sector + nsec < cur_sector) {
                    resp_status = VIRTIO_BLK_S_IOERR;
                    break;
                }
                const uint8_t *src = rv64_ram_ptr(cpu, bufs_addr[i], len);
                if (!src || !v->backend.write ||
                    !v->backend.write(v->backend.userdata, cur_sector, src, nsec)) {
                    resp_status = VIRTIO_BLK_S_IOERR;
                    break;
                }
                cur_sector += nsec;
            }
        }
    } else if (req_type == VIRTIO_BLK_T_FLUSH) {
        if (v->backend.flush && !v->backend.flush(v->backend.userdata)) {
            resp_status = VIRTIO_BLK_S_IOERR;
        }
    } else if (req_type == VIRTIO_BLK_T_GET_ID) {
        char dev_id[20];
        rv64_memzero(dev_id, sizeof(dev_id));
        rv64_memcpy(dev_id, "rv64emu-blk", 11);
        dev_id[11] = (char)('0' + slot);
        if (nbufs >= 3) {
            uint32_t ncopy = bufs_len[1] < 20u ? bufs_len[1] : 20u;
            uint8_t *dst = rv64_ram_ptr(cpu, bufs_addr[1], ncopy);
            if (dst) {
                rv64_memcpy(dst, dev_id, ncopy);
                total_written += ncopy;
            }
        }
    } else {
        resp_status = VIRTIO_BLK_S_UNSUPP;
    }

    *status_ptr = resp_status;

    /* Push completion onto Used Ring */
    uint8_t *used_hdr = rv64_ram_ptr(cpu, v->queue_device, 4);
    if (!used_hdr) return;
    uint16_t used_idx = rd_le16(used_hdr + 2);
    uint32_t ring_slot = (uint32_t)(used_idx % qnum);
    uint8_t *elem = rv64_ram_ptr(cpu, v->queue_device + 4ull + (uint64_t)ring_slot * 8ull, 8);
    if (!elem) return;
    wr_le32(elem + 0, (uint32_t)head);
    wr_le32(elem + 4, total_written);
    wr_le16(used_hdr + 2, (uint16_t)(used_idx + 1u));
}

static void virtio_blk_notify(rv64_state_t *cpu, uint32_t slot) {
    rv64_virtio_blk_t *v = &cpu->blk[slot];
    if (!v->attached || !v->queue_ready || v->queue_num == 0) {
        return;
    }

    const uint8_t *avail_hdr = rv64_ram_ptr(cpu, v->queue_driver, 4);
    if (!avail_hdr) return;
    uint16_t avail_idx = rd_le16(avail_hdr + 2);

    bool processed = false;
    while (v->last_avail_idx != avail_idx) {
        uint32_t ring_slot = (uint32_t)(v->last_avail_idx % v->queue_num);
        const uint8_t *ring_ent = rv64_ram_ptr(cpu, v->queue_driver + 4ull + (uint64_t)ring_slot * 2ull, 2);
        if (!ring_ent) break;
        uint16_t head = rd_le16(ring_ent);
        virtio_blk_process_chain(cpu, slot, head);
        v->last_avail_idx++;
        processed = true;
    }

    if (processed) {
        v->interrupt_status |= 1u;
        rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_BLK + slot, true);
    }
}

uint32_t rv64_virtio_blk_read(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size) {
    if (slot >= RV64_MAX_VIRTIO_BLK) return 0;
    const rv64_virtio_blk_t *v = &cpu->blk[slot];
    if (!v->attached) {
        return 0;
    }

    /* Device config space: 64-bit sector capacity at 0x100..0x107 */
    if (offset >= VIRTIO_MMIO_CONFIG && offset < VIRTIO_MMIO_CONFIG + 8u) {
        uint64_t cap = v->backend.capacity_sectors;
        uint32_t shift = (offset - VIRTIO_MMIO_CONFIG) * 8u;
        uint64_t shifted = cap >> shift;
        if (size == 1) return (uint32_t)(shifted & 0xFFu);
        if (size == 2) return (uint32_t)(shifted & 0xFFFFu);
        return (uint32_t)(shifted & 0xFFFFFFFFu);
    }

    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:       return VIRTIO_MAGIC;
    case VIRTIO_MMIO_VERSION:           return 2u;
    case VIRTIO_MMIO_DEVICE_ID:         return VIRTIO_DEV_BLK;
    case VIRTIO_MMIO_VENDOR_ID:         return VIRTIO_VENDOR_QEMU;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        if (v->device_features_sel == 0) {
            return VIRTIO_BLK_F_FLUSH | (v->backend.read_only ? VIRTIO_BLK_F_RO : 0u);
        }
        if (v->device_features_sel == 1) {
            return VIRTIO_F_VERSION_1_HI;
        }
        return 0;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return (v->queue_sel == 0) ? VIRTIO_QUEUE_MAX : 0u;
    case VIRTIO_MMIO_QUEUE_READY:
        return (v->queue_sel == 0) ? v->queue_ready : 0u;
    case VIRTIO_MMIO_INTERRUPT_STATUS:
        return v->interrupt_status;
    case VIRTIO_MMIO_STATUS:
        return v->status;
    case VIRTIO_MMIO_CONFIG_GENERATION:
        return v->config_gen;
    default:
        return 0;
    }
}

void rv64_virtio_blk_write(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size, uint32_t val) {
    (void)size;
    if (slot >= RV64_MAX_VIRTIO_BLK) return;
    rv64_virtio_blk_t *v = &cpu->blk[slot];
    if (!v->attached) {
        return;
    }

    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        v->device_features_sel = val;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (v->driver_features_sel < 2u) {
            v->driver_features[v->driver_features_sel] = val;
        }
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        v->driver_features_sel = val;
        break;
    case VIRTIO_MMIO_QUEUE_SEL:
        v->queue_sel = val;
        break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (v->queue_sel == 0) {
            v->queue_num = (val <= VIRTIO_QUEUE_MAX) ? val : VIRTIO_QUEUE_MAX;
        }
        break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (v->queue_sel == 0) {
            v->queue_ready = val & 1u;
            if (!v->queue_ready) {
                v->last_avail_idx = 0;
            }
        }
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        if (val == 0) {
            virtio_blk_notify(cpu, slot);
        }
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK:
        v->interrupt_status &= ~val;
        if (v->interrupt_status == 0) {
            rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_BLK + slot, false);
        }
        break;
    case VIRTIO_MMIO_STATUS:
        if (val == 0) {
            rv64_virtio_blk_reset(cpu, slot);
        } else {
            v->status = val;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
        if (v->queue_sel == 0) v->queue_desc = (v->queue_desc & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
        if (v->queue_sel == 0) v->queue_desc = (v->queue_desc & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW:
        if (v->queue_sel == 0) v->queue_driver = (v->queue_driver & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH:
        if (v->queue_sel == 0) v->queue_driver = (v->queue_driver & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW:
        if (v->queue_sel == 0) v->queue_device = (v->queue_device & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH:
        if (v->queue_sel == 0) v->queue_device = (v->queue_device & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    default:
        break;
    }
}
