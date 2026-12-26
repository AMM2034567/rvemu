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

/* Virtio-net constants */
#define VIRTIO_MAGIC            0x74726976u /* "virt" */
#define VIRTIO_DEV_NET          1u
#define VIRTIO_VENDOR_QEMU      0x554D4551u
#define VIRTIO_NET_HDR_SIZE     12u         /* virtio_net_hdr_v1 (VERSION_1) */

#define VIRTIO_NET_F_MAC        (1u << 5)
#define VIRTIO_NET_F_STATUS     (1u << 16)
#define VIRTIO_F_VERSION_1_HI   (1u << 0)   /* bit 32 */
#define VIRTIO_NET_S_LINK_UP    1u

#define VIRTQ_DESC_F_NEXT       1u
#define VIRTQ_DESC_F_WRITE      2u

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

void rv64_virtio_net_reset(rv64_state_t *cpu) {
    rv64_virtio_net_t *n = &cpu->net;
    bool attached = n->attached;
    uint8_t mac[6];
    rv64_memcpy(mac, n->mac, 6);
    rv64_net_tx_cb cb = n->tx_cb;
    void *ud = n->tx_userdata;
    rv64_memzero(n, sizeof(*n));
    n->attached = attached;
    rv64_memcpy(n->mac, mac, 6);
    n->tx_cb = cb;
    n->tx_userdata = ud;
    rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_NET, false);
}

void rv64_attach_net(rv64_state_t *cpu, const uint8_t *mac, rv64_net_tx_cb tx_cb, void *userdata) {
    rv64_virtio_net_t *n = &cpu->net;
    if (tx_cb || mac) {
        n->attached = true;
        if (mac) {
            rv64_memcpy(n->mac, mac, 6);
        } else {
            static const uint8_t default_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
            rv64_memcpy(n->mac, default_mac, 6);
        }
        n->tx_cb = tx_cb;
        n->tx_userdata = userdata;
    } else {
        n->attached = false;
        n->tx_cb = NULL;
        n->tx_userdata = NULL;
    }
}

static void virtio_net_push_used(rv64_state_t *cpu, rv64_virtio_queue_t *q,
                                 uint16_t head, uint32_t written) {
    uint8_t *used_hdr = rv64_ram_ptr(cpu, q->queue_device, 4);
    if (!used_hdr || q->queue_num == 0) return;
    uint16_t used_idx = rd_le16(used_hdr + 2);
    uint32_t slot = (uint32_t)(used_idx % q->queue_num);
    uint8_t *elem = rv64_ram_ptr(cpu, q->queue_device + 4ull + (uint64_t)slot * 8ull, 8);
    if (!elem) return;
    wr_le32(elem + 0, (uint32_t)head);
    wr_le32(elem + 4, written);
    wr_le16(used_hdr + 2, (uint16_t)(used_idx + 1u));
}

bool rv64_net_push_rx(rv64_state_t *cpu, const uint8_t *frame, uint32_t len) {
    rv64_virtio_net_t *n = &cpu->net;
    rv64_virtio_queue_t *q = &n->queues[0];
    if (!n->attached || !q->queue_ready || q->queue_num == 0) return false;
    if (len == 0 || len > RV64_NET_MAX_FRAME) return false;

    const uint8_t *avail_hdr = rv64_ram_ptr(cpu, q->queue_driver, 4);
    if (!avail_hdr) return false;
    uint16_t avail_idx = rd_le16(avail_hdr + 2);
    if (q->last_avail_idx == avail_idx) return false; /* Guest has no free RX descriptors */

    uint32_t slot = (uint32_t)(q->last_avail_idx % q->queue_num);
    const uint8_t *ring_ent = rv64_ram_ptr(cpu, q->queue_driver + 4ull + (uint64_t)slot * 2ull, 2);
    if (!ring_ent) return false;
    uint16_t head = rd_le16(ring_ent);

    /* Build 12-byte virtio_net_hdr_v1 + Ethernet frame */
    uint8_t pkt[VIRTIO_NET_HDR_SIZE + RV64_NET_MAX_FRAME];
    rv64_memzero(pkt, VIRTIO_NET_HDR_SIZE);
    wr_le16(pkt + 10, 1u); /* num_buffers = 1 */
    rv64_memcpy(pkt + VIRTIO_NET_HDR_SIZE, frame, len);
    uint32_t total = VIRTIO_NET_HDR_SIZE + len;

    uint32_t copied = 0;
    uint16_t idx = head;
    for (uint32_t hop = 0; hop < q->queue_num && copied < total; ++hop) {
        if (idx >= q->queue_num) break;
        const uint8_t *dp = rv64_ram_ptr(cpu, q->queue_desc + (uint64_t)idx * 16ull, 16);
        if (!dp) break;
        uint64_t addr = rd_le64(dp + 0);
        uint32_t dlen = rd_le32(dp + 8);
        uint16_t flags = rd_le16(dp + 12);
        uint16_t next = rd_le16(dp + 14);
        if (flags & VIRTQ_DESC_F_WRITE) {
            uint32_t rem = total - copied;
            uint32_t chunk = (dlen < rem) ? dlen : rem;
            uint8_t *dst = rv64_ram_ptr(cpu, addr, chunk);
            if (dst) {
                rv64_memcpy(dst, pkt + copied, chunk);
                copied += chunk;
            }
        }
        if (!(flags & VIRTQ_DESC_F_NEXT)) break;
        idx = next;
    }

    if (copied < total) return false;

    q->last_avail_idx++;
    virtio_net_push_used(cpu, q, head, total);
    n->interrupt_status |= 1u;
    rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_NET, true);
    return true;
}

static void virtio_net_notify_tx(rv64_state_t *cpu) {
    rv64_virtio_net_t *n = &cpu->net;
    rv64_virtio_queue_t *q = &n->queues[1];
    if (!n->attached || !q->queue_ready || q->queue_num == 0) return;

    const uint8_t *avail_hdr = rv64_ram_ptr(cpu, q->queue_driver, 4);
    if (!avail_hdr) return;
    uint16_t avail_idx = rd_le16(avail_hdr + 2);

    uint8_t pkt[VIRTIO_NET_HDR_SIZE + RV64_NET_MAX_FRAME];
    bool processed = false;

    while (q->last_avail_idx != avail_idx) {
        uint32_t slot = (uint32_t)(q->last_avail_idx % q->queue_num);
        const uint8_t *ring_ent = rv64_ram_ptr(cpu, q->queue_driver + 4ull + (uint64_t)slot * 2ull, 2);
        if (!ring_ent) break;
        uint16_t head = rd_le16(ring_ent);

        uint32_t total = 0;
        uint16_t idx = head;
        for (uint32_t hop = 0; hop < q->queue_num; ++hop) {
            if (idx >= q->queue_num) break;
            const uint8_t *dp = rv64_ram_ptr(cpu, q->queue_desc + (uint64_t)idx * 16ull, 16);
            if (!dp) break;
            uint64_t addr = rd_le64(dp + 0);
            uint32_t dlen = rd_le32(dp + 8);
            uint16_t flags = rd_le16(dp + 12);
            uint16_t next = rd_le16(dp + 14);
            if (!(flags & VIRTQ_DESC_F_WRITE)) {
                uint32_t space = (uint32_t)sizeof(pkt) - total;
                uint32_t chunk = (dlen < space) ? dlen : space;
                const uint8_t *src = rv64_ram_ptr(cpu, addr, chunk);
                if (src) {
                    rv64_memcpy(pkt + total, src, chunk);
                    total += chunk;
                }
            }
            if (!(flags & VIRTQ_DESC_F_NEXT)) break;
            idx = next;
        }

        if (total > VIRTIO_NET_HDR_SIZE && n->tx_cb) {
            n->tx_cb(n->tx_userdata, pkt + VIRTIO_NET_HDR_SIZE, total - VIRTIO_NET_HDR_SIZE);
        }

        q->last_avail_idx++;
        virtio_net_push_used(cpu, q, head, 0u);
        processed = true;
    }

    if (processed) {
        n->interrupt_status |= 1u;
        rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_NET, true);
    }
}

uint32_t rv64_virtio_net_read(rv64_state_t *cpu, uint32_t offset, uint32_t size) {
    const rv64_virtio_net_t *n = &cpu->net;
    if (!n->attached) return 0;

    /* Config space: 0x100..0x105 = MAC, 0x106..0x107 = status (LINK_UP) */
    if (offset >= VIRTIO_MMIO_CONFIG && offset < VIRTIO_MMIO_CONFIG + 8u) {
        uint8_t cfg[8];
        rv64_memcpy(cfg, n->mac, 6);
        wr_le16(cfg + 6, VIRTIO_NET_S_LINK_UP);
        uint32_t off = offset - VIRTIO_MMIO_CONFIG;
        uint32_t v = 0;
        for (uint32_t i = 0; i < size && off + i < 8u; ++i) {
            v |= ((uint32_t)cfg[off + i]) << (i * 8u);
        }
        return v;
    }

    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:       return VIRTIO_MAGIC;
    case VIRTIO_MMIO_VERSION:           return 2u;
    case VIRTIO_MMIO_DEVICE_ID:         return VIRTIO_DEV_NET;
    case VIRTIO_MMIO_VENDOR_ID:         return VIRTIO_VENDOR_QEMU;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        if (n->device_features_sel == 0) return VIRTIO_NET_F_MAC | VIRTIO_NET_F_STATUS;
        if (n->device_features_sel == 1) return VIRTIO_F_VERSION_1_HI;
        return 0;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return (n->queue_sel < 2u) ? RV64_NET_QUEUE_MAX : 0u;
    case VIRTIO_MMIO_QUEUE_READY:
        return (n->queue_sel < 2u) ? n->queues[n->queue_sel].queue_ready : 0u;
    case VIRTIO_MMIO_INTERRUPT_STATUS:
        return n->interrupt_status;
    case VIRTIO_MMIO_STATUS:
        return n->status;
    case VIRTIO_MMIO_CONFIG_GENERATION:
        return n->config_gen;
    default:
        return 0;
    }
}

void rv64_virtio_net_write(rv64_state_t *cpu, uint32_t offset, uint32_t size, uint32_t val) {
    (void)size;
    rv64_virtio_net_t *n = &cpu->net;
    if (!n->attached) return;

    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        n->device_features_sel = val;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (n->driver_features_sel < 2u) n->driver_features[n->driver_features_sel] = val;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        n->driver_features_sel = val;
        break;
    case VIRTIO_MMIO_QUEUE_SEL:
        n->queue_sel = val;
        break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (n->queue_sel < 2u) {
            n->queues[n->queue_sel].queue_num = (val <= RV64_NET_QUEUE_MAX) ? val : RV64_NET_QUEUE_MAX;
        }
        break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (n->queue_sel < 2u) {
            n->queues[n->queue_sel].queue_ready = val & 1u;
            if (!n->queues[n->queue_sel].queue_ready) {
                n->queues[n->queue_sel].last_avail_idx = 0;
            }
        }
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        if (val == 1u) {
            virtio_net_notify_tx(cpu);
        }
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK:
        n->interrupt_status &= ~val;
        if (n->interrupt_status == 0) {
            rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_NET, false);
        }
        break;
    case VIRTIO_MMIO_STATUS:
        if (val == 0) {
            rv64_virtio_net_reset(cpu);
        } else {
            n->status = val;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
        if (n->queue_sel < 2u) n->queues[n->queue_sel].queue_desc = (n->queues[n->queue_sel].queue_desc & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
        if (n->queue_sel < 2u) n->queues[n->queue_sel].queue_desc = (n->queues[n->queue_sel].queue_desc & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW:
        if (n->queue_sel < 2u) n->queues[n->queue_sel].queue_driver = (n->queues[n->queue_sel].queue_driver & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH:
        if (n->queue_sel < 2u) n->queues[n->queue_sel].queue_driver = (n->queues[n->queue_sel].queue_driver & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW:
        if (n->queue_sel < 2u) n->queues[n->queue_sel].queue_device = (n->queues[n->queue_sel].queue_device & ~0xFFFFFFFFull) | val;
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH:
        if (n->queue_sel < 2u) n->queues[n->queue_sel].queue_device = (n->queues[n->queue_sel].queue_device & 0xFFFFFFFFull) | ((uint64_t)val << 32);
        break;
    default:
        break;
    }
}
