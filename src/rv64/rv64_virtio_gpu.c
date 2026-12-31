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
#define VIRTIO_MMIO_SHM_SEL             0x0ACu
#define VIRTIO_MMIO_SHM_LEN_LOW         0x0B0u
#define VIRTIO_MMIO_SHM_LEN_HIGH        0x0B4u
#define VIRTIO_MMIO_CONFIG_GENERATION   0x0FCu
#define VIRTIO_MMIO_CONFIG              0x100u

/* Virtio-GPU 2D constants (OASIS Virtio 1.2 §5.7) */
#define VIRTIO_MAGIC                    0x74726976u
#define VIRTIO_DEV_GPU                  16u
#define VIRTIO_VENDOR_QEMU              0x554D4551u
#define VIRTIO_F_VERSION_1_HI           (1u << 0)

#define VIRTQ_DESC_F_NEXT               1u
#define VIRTQ_DESC_F_WRITE              2u

/* Virtio-GPU command types */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100u
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101u
#define VIRTIO_GPU_CMD_RESOURCE_UNREF          0x0102u
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103u
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104u
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105u
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106u
#define VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING 0x0107u
#define VIRTIO_GPU_CMD_UPDATE_CURSOR           0x0300u
#define VIRTIO_GPU_CMD_MOVE_CURSOR             0x0301u

/* Virtio-GPU response types */
#define VIRTIO_GPU_RESP_OK_NODATA              0x1100u
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO        0x1101u
#define VIRTIO_GPU_RESP_ERR_UNSPEC             0x1200u
#define VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY      0x1201u
#define VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID 0x1202u
#define VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID 0x1203u
#define VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER  0x1205u

/* Virtio-GPU 2D formats */
#define VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM 1u
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM 2u
#define VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM 3u
#define VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM 4u
#define VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM 67u
#define VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM 68u
#define VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM 121u
#define VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM 134u

#define GPU_CTRL_HDR_SIZE 24u
#define GPU_MAX_SG        32u

#if defined(__GNUC__) || defined(__clang__)
#define GPU_NOINLINE __attribute__((noinline))
#else
#define GPU_NOINLINE
#endif

typedef struct {
    uint64_t addr;
    uint32_t len;
} gpu_sg_t;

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

static inline void wr_le64(uint8_t *p, uint64_t v) {
    wr_le32(p + 0, (uint32_t)(v & 0xFFFFFFFFull));
    wr_le32(p + 4, (uint32_t)(v >> 32));
}

void rv64_attach_gpu(rv64_state_t *cpu, rv64_gpu_backing_t *pool, uint32_t cap) {
    cpu->gpu.backing_pool = pool;
    cpu->gpu.backing_cap = pool ? cap : 0u;
    cpu->gpu.backing_used = 0u;
    cpu->gpu.attached = (pool != NULL && cap > 0u);
}

void rv64_attach_gpu_cursor(rv64_state_t *cpu, uint8_t *cursor_rgba) {
    cpu->gpu.cursor_rgba = cursor_rgba;
    if (cursor_rgba) {
        rv64_memzero(cursor_rgba, (size_t)RV64_GPU_CURSOR_MAX * RV64_GPU_CURSOR_MAX * 4u);
    }
}

void rv64_virtio_gpu_reset(rv64_state_t *cpu) {
    rv64_virtio_gpu_t *g = &cpu->gpu;
    bool attached = g->attached;
    rv64_gpu_backing_t *pool = g->backing_pool;
    uint32_t cap = g->backing_cap;
    uint8_t *cursor_rgba = g->cursor_rgba;
    rv64_memzero(g, sizeof(*g));
    g->attached = attached;
    g->backing_pool = pool;
    g->backing_cap = cap;
    g->cursor_rgba = cursor_rgba;
    if (cursor_rgba) {
        rv64_memzero(cursor_rgba, (size_t)RV64_GPU_CURSOR_MAX * RV64_GPU_CURSOR_MAX * 4u);
        g->cursor_img_dirty = true;
        g->cursor_pos_dirty = true;
    }
    rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_GPU, false);
}

static bool gpu_format_supported(uint32_t fmt) {
    switch (fmt) {
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
    case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
    case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
        return true;
    default:
        return false;
    }
}

/* Convert one 32-bpp source pixel to canonical little-endian a8r8g8b8 ([B, G, R, 0xFF]) */
static inline void gpu_swizzle_pixel(uint32_t fmt, const uint8_t *src, uint8_t *dst) {
    uint8_t r = 0, g = 0, b = 0;
    switch (fmt) {
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
        b = src[0]; g = src[1]; r = src[2];
        break;
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
        r = src[1]; g = src[2]; b = src[3];
        break;
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
        r = src[0]; g = src[1]; b = src[2];
        break;
    case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM:
    case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM:
        b = src[1]; g = src[2]; r = src[3];
        break;
    default:
        b = src[0]; g = src[1]; r = src[2];
        break;
    }
    dst[0] = b;
    dst[1] = g;
    dst[2] = r;
    dst[3] = 0xFFu;
}

static rv64_gpu_resource_t *gpu_find_res(rv64_virtio_gpu_t *g, uint32_t res_id) {
    if (res_id == 0) return NULL;
    for (uint32_t i = 0; i < RV64_GPU_MAX_RESOURCES; ++i) {
        if (g->resources[i].active && g->resources[i].resource_id == res_id) {
            return &g->resources[i];
        }
    }
    return NULL;
}

static GPU_NOINLINE void gpu_detach_backing(rv64_virtio_gpu_t *g, rv64_gpu_resource_t *res) {
    if (!res || res->backing_count == 0) return;
    uint32_t start = res->backing_start;
    uint32_t count = res->backing_count;
    if (g->backing_pool && start + count <= g->backing_used) {
        uint32_t tail = g->backing_used - (start + count);
        for (uint32_t i = 0; i < tail; ++i) {
            g->backing_pool[start + i] = g->backing_pool[start + count + i];
        }
        g->backing_used -= count;
        for (uint32_t i = 0; i < RV64_GPU_MAX_RESOURCES; ++i) {
            if (g->resources[i].active && g->resources[i].backing_count > 0 &&
                g->resources[i].backing_start > start) {
                g->resources[i].backing_start -= count;
            }
        }
    }
    res->backing_start = 0;
    res->backing_count = 0;
}

/* Read `len` bytes from guest scatter-gather backing starting at `byte_off` */
static bool gpu_backing_read(rv64_state_t *cpu, const rv64_gpu_resource_t *res,
                             uint64_t byte_off, uint8_t *dst, uint32_t len,
                             uint32_t *hint_idx, uint64_t *hint_off) {
    const rv64_virtio_gpu_t *g = &cpu->gpu;
    if (!g->backing_pool || res->backing_count == 0) return false;

    uint32_t idx = 0;
    uint64_t cur = 0;
    if (hint_idx && hint_off && byte_off >= *hint_off && *hint_idx < res->backing_count) {
        idx = *hint_idx;
        cur = *hint_off;
    }

    while (idx < res->backing_count) {
        const rv64_gpu_backing_t *ent = &g->backing_pool[res->backing_start + idx];
        if (byte_off < cur + ent->len) break;
        cur += ent->len;
        idx++;
    }

    uint32_t copied = 0;
    while (copied < len && idx < res->backing_count) {
        const rv64_gpu_backing_t *ent = &g->backing_pool[res->backing_start + idx];
        uint64_t pos = byte_off + copied;
        uint64_t in_ent = pos - cur;
        uint64_t avail = (uint64_t)ent->len - in_ent;
        uint32_t take = (uint32_t)((avail < (uint64_t)(len - copied)) ? avail : (uint64_t)(len - copied));
        const uint8_t *src = rv64_ram_ptr(cpu, ent->addr + in_ent, take);
        if (!src) return false;
        rv64_memcpy(dst + copied, src, take);
        copied += take;
        if (in_ent + take >= ent->len) {
            cur += ent->len;
            idx++;
        }
    }

    if (hint_idx && hint_off) {
        *hint_idx = idx;
        *hint_off = cur;
    }
    return copied == len;
}

/* Blit rectangle (rx, ry, rw, rh) of `res` into shared cpu->fb */
static GPU_NOINLINE bool gpu_blit_to_fb(rv64_state_t *cpu, const rv64_gpu_resource_t *res,
                           uint32_t rx, uint32_t ry, uint32_t rw, uint32_t rh,
                           uint64_t src_offset, bool use_explicit_offset) {
    if (!cpu->fb || cpu->fb_width == 0 || cpu->fb_height == 0) return false;
    if (!res || res->backing_count == 0) return false;
    if (rx >= res->width || ry >= res->height) return false;
    if (rw == 0 || rh == 0) return true;
    if (rw > res->width - rx) rw = res->width - rx;
    if (rh > res->height - ry) rh = res->height - ry;

    uint32_t fb_w = cpu->fb_width;
    uint32_t fb_h = cpu->fb_height;
    uint32_t dst_stride = fb_w * 4u;
    uint32_t src_stride = res->width * 4u;

    /* Clip against current framebuffer dimensions */
    if (rx >= fb_w || ry >= fb_h) return true;
    uint32_t draw_w = (rw <= fb_w - rx) ? rw : (fb_w - rx);
    uint32_t draw_h = (rh <= fb_h - ry) ? rh : (fb_h - ry);
    if ((uint64_t)fb_h * dst_stride > cpu->fb_size) return false;

    uint8_t row_buf[1280 * 4];
    uint32_t hint_idx = 0;
    uint64_t hint_off = 0;

    bool fast_bgra = (res->format == VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM ||
                      res->format == VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM);

    for (uint32_t row = 0; row < draw_h; ++row) {
        uint64_t row_src_off = use_explicit_offset
            ? (src_offset + (uint64_t)row * src_stride)
            : (((uint64_t)(ry + row) * res->width + rx) * 4ull);
        uint32_t row_bytes = draw_w * 4u;
        if (row_bytes > sizeof(row_buf)) {
            /* Fallback chunked path if display ever exceeds 1280 px wide */
            uint32_t done = 0;
            while (done < draw_w) {
                uint32_t chunk_px = draw_w - done;
                if (chunk_px > 1280u) chunk_px = 1280u;
                uint32_t chunk_bytes = chunk_px * 4u;
                if (!gpu_backing_read(cpu, res, row_src_off + done * 4ull, row_buf, chunk_bytes, &hint_idx, &hint_off)) {
                    return false;
                }
                uint8_t *dst = cpu->fb + (uint64_t)(ry + row) * dst_stride + (uint64_t)(rx + done) * 4ull;
                for (uint32_t x = 0; x < chunk_px; ++x) {
                    if (fast_bgra) {
                        dst[x * 4 + 0] = row_buf[x * 4 + 0];
                        dst[x * 4 + 1] = row_buf[x * 4 + 1];
                        dst[x * 4 + 2] = row_buf[x * 4 + 2];
                        dst[x * 4 + 3] = 0xFFu;
                    } else {
                        gpu_swizzle_pixel(res->format, row_buf + x * 4, dst + x * 4);
                    }
                }
                done += chunk_px;
            }
            continue;
        }

        if (!gpu_backing_read(cpu, res, row_src_off, row_buf, row_bytes, &hint_idx, &hint_off)) {
            return false;
        }
        uint8_t *dst = cpu->fb + (uint64_t)(ry + row) * dst_stride + (uint64_t)rx * 4ull;
        if (fast_bgra) {
            for (uint32_t x = 0; x < draw_w; ++x) {
                dst[x * 4 + 0] = row_buf[x * 4 + 0];
                dst[x * 4 + 1] = row_buf[x * 4 + 1];
                dst[x * 4 + 2] = row_buf[x * 4 + 2];
                dst[x * 4 + 3] = 0xFFu;
            }
        } else {
            for (uint32_t x = 0; x < draw_w; ++x) {
                gpu_swizzle_pixel(res->format, row_buf + x * 4, dst + x * 4);
            }
        }
    }

    cpu->fb_dirty = true;
    return true;
}

static GPU_NOINLINE uint32_t sg_read(rv64_state_t *cpu, const gpu_sg_t *sgs, uint32_t count,
                        uint32_t byte_off, uint8_t *dst, uint32_t len) {
    uint32_t cur = 0;
    uint32_t copied = 0;
    for (uint32_t i = 0; i < count && copied < len; ++i) {
        if (byte_off + copied < cur + sgs[i].len) {
            uint32_t in_sg = (byte_off + copied) - cur;
            uint32_t avail = sgs[i].len - in_sg;
            uint32_t take = (avail < (len - copied)) ? avail : (len - copied);
            const uint8_t *src = rv64_ram_ptr(cpu, sgs[i].addr + in_sg, take);
            if (!src) return copied;
            rv64_memcpy(dst + copied, src, take);
            copied += take;
        }
        cur += sgs[i].len;
    }
    return copied;
}

static GPU_NOINLINE uint32_t sg_write(rv64_state_t *cpu, const gpu_sg_t *sgs, uint32_t count,
                         uint32_t byte_off, const uint8_t *src, uint32_t len) {
    uint32_t cur = 0;
    uint32_t copied = 0;
    for (uint32_t i = 0; i < count && copied < len; ++i) {
        if (byte_off + copied < cur + sgs[i].len) {
            uint32_t in_sg = (byte_off + copied) - cur;
            uint32_t avail = sgs[i].len - in_sg;
            uint32_t take = (avail < (len - copied)) ? avail : (len - copied);
            uint8_t *dst = rv64_ram_ptr(cpu, sgs[i].addr + in_sg, take);
            if (!dst) return copied;
            rv64_memcpy(dst, src + copied, take);
            copied += take;
        }
        cur += sgs[i].len;
    }
    return copied;
}

static void virtio_gpu_push_used(rv64_state_t *cpu, rv64_virtio_queue_t *q,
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

static uint32_t gpu_write_resp_hdr(rv64_state_t *cpu, const gpu_sg_t *ins, uint32_t n_in,
                                   uint32_t resp_type, const uint8_t req_hdr[GPU_CTRL_HDR_SIZE]) {
    uint8_t resp[GPU_CTRL_HDR_SIZE];
    rv64_memzero(resp, sizeof(resp));
    wr_le32(resp + 0, resp_type);
    wr_le32(resp + 4, rd_le32(req_hdr + 4)); /* echo flags (e.g. FENCE) */
    wr_le64(resp + 8, rd_le64(req_hdr + 8)); /* echo fence_id */
    wr_le32(resp + 16, rd_le32(req_hdr + 16)); /* ctx_id */
    return sg_write(cpu, ins, n_in, 0, resp, sizeof(resp));
}

/* Convert one 32-bpp source pixel to straight RGBA ([R, G, B, A]) preserving alpha for cursor overlay */
static inline void gpu_swizzle_cursor_rgba(uint32_t fmt, const uint8_t *src, uint8_t *dst) {
    uint8_t r = 0, g = 0, b = 0, a = 0xFFu;
    switch (fmt) {
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM: b = src[0]; g = src[1]; r = src[2]; a = src[3]; break;
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM: b = src[0]; g = src[1]; r = src[2]; a = 0xFFu;  break;
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM: a = src[0]; r = src[1]; g = src[2]; b = src[3]; break;
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM: a = 0xFFu;  r = src[1]; g = src[2]; b = src[3]; break;
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM: r = src[0]; g = src[1]; b = src[2]; a = src[3]; break;
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM: r = src[0]; g = src[1]; b = src[2]; a = 0xFFu;  break;
    case VIRTIO_GPU_FORMAT_A8B8G8R8_UNORM: a = src[0]; b = src[1]; g = src[2]; r = src[3]; break;
    case VIRTIO_GPU_FORMAT_X8B8G8R8_UNORM: a = 0xFFu;  b = src[1]; g = src[2]; r = src[3]; break;
    default:                               b = src[0]; g = src[1]; r = src[2]; a = src[3]; break;
    }
    dst[0] = r;
    dst[1] = g;
    dst[2] = b;
    dst[3] = a;
}

static GPU_NOINLINE void gpu_handle_cursor(rv64_state_t *cpu, const gpu_sg_t *outs, uint32_t n_out) {
    rv64_virtio_gpu_t *g = &cpu->gpu;
    uint8_t cmd_buf[56];
    if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < 40u) {
        return;
    }
    uint32_t cmd = rd_le32(cmd_buf + 0);
    uint32_t scanout_id = rd_le32(cmd_buf + 24);
    if (scanout_id != 0u) return;
    int32_t cx = (int32_t)rd_le32(cmd_buf + 28);
    int32_t cy = (int32_t)rd_le32(cmd_buf + 32);

    if (cmd == VIRTIO_GPU_CMD_MOVE_CURSOR) {
        g->cursor_x = cx;
        g->cursor_y = cy;
        g->cursor_pos_dirty = true;
        return;
    }

    if (cmd != VIRTIO_GPU_CMD_UPDATE_CURSOR) return;
    if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) return;

    uint32_t res_id = rd_le32(cmd_buf + 40);
    uint32_t hot_x = rd_le32(cmd_buf + 44);
    uint32_t hot_y = rd_le32(cmd_buf + 48);

    g->cursor_x = cx;
    g->cursor_y = cy;
    g->cursor_hot_x = hot_x;
    g->cursor_hot_y = hot_y;
    g->cursor_pos_dirty = true;

    if (res_id == 0u) {
        g->cursor_visible = false;
        g->cursor_res_id = 0u;
        g->cursor_img_dirty = true;
        return;
    }

    rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
    if (!res || !g->cursor_rgba || res->backing_count == 0u) {
        return;
    }

    uint32_t cw = res->width <= RV64_GPU_CURSOR_MAX ? res->width : RV64_GPU_CURSOR_MAX;
    uint32_t ch = res->height <= RV64_GPU_CURSOR_MAX ? res->height : RV64_GPU_CURSOR_MAX;
    uint8_t row_buf[RV64_GPU_CURSOR_MAX * 4u];
    uint32_t hint_idx = 0;
    uint64_t hint_off = 0;

    rv64_memzero(g->cursor_rgba, (size_t)RV64_GPU_CURSOR_MAX * RV64_GPU_CURSOR_MAX * 4u);
    for (uint32_t row = 0; row < ch; ++row) {
        uint64_t src_off = (uint64_t)row * res->width * 4ull;
        if (!gpu_backing_read(cpu, res, src_off, row_buf, cw * 4u, &hint_idx, &hint_off)) {
            return;
        }
        uint8_t *dst = g->cursor_rgba + (size_t)row * cw * 4u;
        for (uint32_t x = 0; x < cw; ++x) {
            gpu_swizzle_cursor_rgba(res->format, row_buf + x * 4u, dst + x * 4u);
        }
    }

    g->cursor_res_id = res_id;
    g->cursor_w = cw;
    g->cursor_h = ch;
    g->cursor_visible = true;
    g->cursor_img_dirty = true;
}

static GPU_NOINLINE uint32_t gpu_handle_ctrl(rv64_state_t *cpu, const gpu_sg_t *outs, uint32_t n_out,
                                const gpu_sg_t *ins, uint32_t n_in) {
    rv64_virtio_gpu_t *g = &cpu->gpu;
    uint8_t hdr[GPU_CTRL_HDR_SIZE];
    if (sg_read(cpu, outs, n_out, 0, hdr, sizeof(hdr)) < sizeof(hdr)) {
        return 0;
    }
    uint32_t cmd = rd_le32(hdr + 0);

    switch (cmd) {
    case VIRTIO_GPU_CMD_GET_DISPLAY_INFO: {
        uint8_t resp[GPU_CTRL_HDR_SIZE + 16u * 24u];
        rv64_memzero(resp, sizeof(resp));
        wr_le32(resp + 0, VIRTIO_GPU_RESP_OK_DISPLAY_INFO);
        wr_le32(resp + 4, rd_le32(hdr + 4));
        wr_le64(resp + 8, rd_le64(hdr + 8));
        /* pmodes[0]: enabled, matching configured framebuffer size */
        uint32_t w = cpu->fb_width ? cpu->fb_width : RV64_FB_DEFAULT_W;
        uint32_t h = cpu->fb_height ? cpu->fb_height : RV64_FB_DEFAULT_H;
        wr_le32(resp + 24 + 0, 0u);  /* r.x */
        wr_le32(resp + 24 + 4, 0u);  /* r.y */
        wr_le32(resp + 24 + 8, w);   /* r.width */
        wr_le32(resp + 24 + 12, h);  /* r.height */
        wr_le32(resp + 24 + 16, 1u); /* enabled */
        wr_le32(resp + 24 + 20, 0u); /* flags */
        return sg_write(cpu, ins, n_in, 0, resp, sizeof(resp));
    }

    case VIRTIO_GPU_CMD_RESOURCE_CREATE_2D: {
        uint8_t cmd_buf[40];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t res_id = rd_le32(cmd_buf + 24);
        uint32_t format = rd_le32(cmd_buf + 28);
        uint32_t width = rd_le32(cmd_buf + 32);
        uint32_t height = rd_le32(cmd_buf + 36);
        if (res_id == 0 || width == 0 || height == 0 || !gpu_format_supported(format)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        if (gpu_find_res(g, res_id) != NULL) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        rv64_gpu_resource_t *slot = NULL;
        for (uint32_t i = 0; i < RV64_GPU_MAX_RESOURCES; ++i) {
            if (!g->resources[i].active) { slot = &g->resources[i]; break; }
        }
        if (!slot) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY, hdr);
        }
        rv64_memzero(slot, sizeof(*slot));
        slot->active = true;
        slot->resource_id = res_id;
        slot->format = format;
        slot->width = width;
        slot->height = height;
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    case VIRTIO_GPU_CMD_RESOURCE_UNREF: {
        uint8_t cmd_buf[32];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t res_id = rd_le32(cmd_buf + 24);
        rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
        if (!res) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        if (g->scanout_res_id == res_id) {
            g->scanout_res_id = 0;
        }
        if (g->cursor_res_id == res_id) {
            g->cursor_res_id = 0;
            g->cursor_visible = false;
            g->cursor_img_dirty = true;
        }
        gpu_detach_backing(g, res);
        rv64_memzero(res, sizeof(*res));
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    case VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: {
        uint8_t cmd_buf[32];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t res_id = rd_le32(cmd_buf + 24);
        uint32_t nr_entries = rd_le32(cmd_buf + 28);
        rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
        if (!res) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        gpu_detach_backing(g, res);
        if (nr_entries == 0) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
        }
        if (!g->backing_pool || nr_entries > g->backing_cap - g->backing_used) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY, hdr);
        }
        uint32_t start = g->backing_used;
        for (uint32_t i = 0; i < nr_entries; ++i) {
            uint8_t ent_buf[16];
            if (sg_read(cpu, outs, n_out, 32u + i * 16u, ent_buf, sizeof(ent_buf)) < sizeof(ent_buf)) {
                return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
            }
            g->backing_pool[start + i].addr = rd_le64(ent_buf + 0);
            g->backing_pool[start + i].len = rd_le32(ent_buf + 8);
            g->backing_pool[start + i].pad = 0;
        }
        res->backing_start = start;
        res->backing_count = nr_entries;
        g->backing_used += nr_entries;
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    case VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING: {
        uint8_t cmd_buf[32];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t res_id = rd_le32(cmd_buf + 24);
        rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
        if (!res) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        gpu_detach_backing(g, res);
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    case VIRTIO_GPU_CMD_SET_SCANOUT: {
        uint8_t cmd_buf[48];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t rx = rd_le32(cmd_buf + 24);
        uint32_t ry = rd_le32(cmd_buf + 28);
        uint32_t rw = rd_le32(cmd_buf + 32);
        uint32_t rh = rd_le32(cmd_buf + 36);
        uint32_t scanout_id = rd_le32(cmd_buf + 40);
        uint32_t res_id = rd_le32(cmd_buf + 44);
        if (scanout_id != 0) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID, hdr);
        }
        if (res_id == 0) {
            g->scanout_res_id = 0;
            g->scanout_x = 0;
            g->scanout_y = 0;
            g->scanout_w = 0;
            g->scanout_h = 0;
            if (cpu->fb && cpu->fb_size > 0) {
                rv64_memzero(cpu->fb, (size_t)cpu->fb_size);
                cpu->fb_dirty = true;
            }
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
        }
        rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
        if (!res) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        g->scanout_res_id = res_id;
        g->scanout_x = rx;
        g->scanout_y = ry;
        g->scanout_w = rw;
        g->scanout_h = rh;
        if (res->backing_count > 0) {
            gpu_blit_to_fb(cpu, res, rx, ry, rw, rh, 0, false);
        }
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    case VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D: {
        uint8_t cmd_buf[56];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t rx = rd_le32(cmd_buf + 24);
        uint32_t ry = rd_le32(cmd_buf + 28);
        uint32_t rw = rd_le32(cmd_buf + 32);
        uint32_t rh = rd_le32(cmd_buf + 36);
        uint64_t offset = rd_le64(cmd_buf + 40);
        uint32_t res_id = rd_le32(cmd_buf + 48);
        rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
        if (!res) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        if (rx > res->width || ry > res->height || rw > res->width - rx || rh > res->height - ry) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        /* Direct blit into shared scanout when targeting active scanout resource */
        if (res_id == g->scanout_res_id && res->backing_count > 0) {
            if (!gpu_blit_to_fb(cpu, res, rx, ry, rw, rh, offset, true)) {
                return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
            }
        }
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    case VIRTIO_GPU_CMD_RESOURCE_FLUSH: {
        uint8_t cmd_buf[48];
        if (sg_read(cpu, outs, n_out, 0, cmd_buf, sizeof(cmd_buf)) < sizeof(cmd_buf)) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER, hdr);
        }
        uint32_t res_id = rd_le32(cmd_buf + 40);
        rv64_gpu_resource_t *res = gpu_find_res(g, res_id);
        if (!res) {
            return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID, hdr);
        }
        if (res_id == g->scanout_res_id) {
            cpu->fb_dirty = true;
        }
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
    }

    default:
        return gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_ERR_UNSPEC, hdr);
    }
}

static void virtio_gpu_notify(rv64_state_t *cpu, uint32_t qidx) {
    rv64_virtio_gpu_t *g = &cpu->gpu;
    if (!g->attached || qidx > 1u) return;
    rv64_virtio_queue_t *q = &g->queues[qidx];
    if (!q->queue_ready || q->queue_num == 0) return;

    const uint8_t *avail_hdr = rv64_ram_ptr(cpu, q->queue_driver, 4);
    if (!avail_hdr) return;
    uint16_t avail_idx = rd_le16(avail_hdr + 2);

    bool processed = false;
    while (q->last_avail_idx != avail_idx) {
        uint32_t rslot = (uint32_t)(q->last_avail_idx % q->queue_num);
        const uint8_t *ring_ent = rv64_ram_ptr(cpu, q->queue_driver + 4ull + (uint64_t)rslot * 2ull, 2);
        if (!ring_ent) break;
        uint16_t head = rd_le16(ring_ent);

        gpu_sg_t outs[GPU_MAX_SG];
        gpu_sg_t ins[GPU_MAX_SG];
        uint32_t n_out = 0, n_in = 0;

        uint16_t idx = head;
        for (uint32_t hop = 0; hop < q->queue_num && hop < GPU_MAX_SG * 2u; ++hop) {
            if (idx >= q->queue_num) break;
            const uint8_t *dp = rv64_ram_ptr(cpu, q->queue_desc + (uint64_t)idx * 16ull, 16);
            if (!dp) break;
            uint64_t addr = rd_le64(dp + 0);
            uint32_t dlen = rd_le32(dp + 8);
            uint16_t flags = rd_le16(dp + 12);
            uint16_t next = rd_le16(dp + 14);
            if (flags & VIRTQ_DESC_F_WRITE) {
                if (n_in < GPU_MAX_SG) { ins[n_in].addr = addr; ins[n_in].len = dlen; n_in++; }
            } else {
                if (n_out < GPU_MAX_SG) { outs[n_out].addr = addr; outs[n_out].len = dlen; n_out++; }
            }
            if (!(flags & VIRTQ_DESC_F_NEXT)) break;
            idx = next;
        }

        uint32_t written = 0;
        if (qidx == 0u) {
            written = gpu_handle_ctrl(cpu, outs, n_out, ins, n_in);
        } else {
            gpu_handle_cursor(cpu, outs, n_out);
            if (n_in > 0) {
                uint8_t hdr[GPU_CTRL_HDR_SIZE];
                if (sg_read(cpu, outs, n_out, 0, hdr, sizeof(hdr)) == sizeof(hdr)) {
                    written = gpu_write_resp_hdr(cpu, ins, n_in, VIRTIO_GPU_RESP_OK_NODATA, hdr);
                }
            }
        }

        q->last_avail_idx++;
        virtio_gpu_push_used(cpu, q, head, written);
        processed = true;
    }

    if (processed) {
        g->interrupt_status |= 1u;
        rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_GPU, true);
    }
}

uint32_t rv64_virtio_gpu_read(rv64_state_t *cpu, uint32_t offset, uint32_t size) {
    const rv64_virtio_gpu_t *g = &cpu->gpu;
    if (!g->attached) return 0;

    if (offset >= VIRTIO_MMIO_CONFIG && offset < VIRTIO_MMIO_CONFIG + 16u) {
        uint8_t cfg[16];
        rv64_memzero(cfg, sizeof(cfg));
        wr_le32(cfg + 0, g->events_read);
        wr_le32(cfg + 4, 0u); /* events_clear */
        wr_le32(cfg + 8, 1u); /* num_scanouts */
        wr_le32(cfg + 12, 0u); /* num_capsets */
        uint32_t off = offset - VIRTIO_MMIO_CONFIG;
        uint32_t v = 0;
        for (uint32_t i = 0; i < size && off + i < sizeof(cfg); ++i) {
            v |= ((uint32_t)cfg[off + i]) << (i * 8u);
        }
        return v;
    }

    const rv64_virtio_queue_t *q = (g->queue_sel < 2u) ? &g->queues[g->queue_sel] : NULL;
    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:       return VIRTIO_MAGIC;
    case VIRTIO_MMIO_VERSION:           return 2u;
    case VIRTIO_MMIO_DEVICE_ID:         return VIRTIO_DEV_GPU;
    case VIRTIO_MMIO_VENDOR_ID:         return VIRTIO_VENDOR_QEMU;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        return (g->device_features_sel == 1u) ? VIRTIO_F_VERSION_1_HI : 0u;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return (g->queue_sel == 0u) ? 64u : (g->queue_sel == 1u ? 16u : 0u);
    case VIRTIO_MMIO_QUEUE_READY:
        return q ? q->queue_ready : 0u;
    case VIRTIO_MMIO_INTERRUPT_STATUS:  return g->interrupt_status;
    case VIRTIO_MMIO_STATUS:            return g->status;
    case VIRTIO_MMIO_SHM_LEN_LOW:
    case VIRTIO_MMIO_SHM_LEN_HIGH:      return 0xFFFFFFFFu; /* no host-visible SHM region */
    case VIRTIO_MMIO_CONFIG_GENERATION: return g->config_gen;
    default:                            return 0u;
    }
}

void rv64_virtio_gpu_write(rv64_state_t *cpu, uint32_t offset, uint32_t size, uint32_t val) {
    (void)size;
    rv64_virtio_gpu_t *g = &cpu->gpu;
    if (!g->attached) return;

    if (offset == VIRTIO_MMIO_CONFIG + 4u) { /* events_clear */
        g->events_read &= ~val;
        return;
    }

    rv64_virtio_queue_t *q = (g->queue_sel < 2u) ? &g->queues[g->queue_sel] : NULL;
    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL: g->device_features_sel = val; break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        if (g->driver_features_sel < 2u) g->driver_features[g->driver_features_sel] = val;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL: g->driver_features_sel = val; break;
    case VIRTIO_MMIO_QUEUE_SEL:           g->queue_sel = val; break;
    case VIRTIO_MMIO_QUEUE_NUM:
        if (q) {
            uint32_t max_n = (g->queue_sel == 0u) ? 64u : 16u;
            q->queue_num = (val <= max_n) ? val : max_n;
        }
        break;
    case VIRTIO_MMIO_QUEUE_READY:
        if (q) q->queue_ready = val & 1u;
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:
        virtio_gpu_notify(cpu, val);
        break;
    case VIRTIO_MMIO_INTERRUPT_ACK:
        g->interrupt_status &= ~val;
        if (g->interrupt_status == 0u) {
            rv64_plic_set_irq(cpu, RV64_IRQ_VIRTIO_GPU, false);
        }
        break;
    case VIRTIO_MMIO_STATUS:
        if (val == 0u) {
            rv64_virtio_gpu_reset(cpu);
        } else {
            g->status = val;
        }
        break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:
        if (q) q->queue_desc = (q->queue_desc & 0xFFFFFFFF00000000ull) | (uint64_t)val;
        break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:
        if (q) q->queue_desc = (q->queue_desc & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_LOW:
        if (q) q->queue_driver = (q->queue_driver & 0xFFFFFFFF00000000ull) | (uint64_t)val;
        break;
    case VIRTIO_MMIO_QUEUE_DRIVER_HIGH:
        if (q) q->queue_driver = (q->queue_driver & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_LOW:
        if (q) q->queue_device = (q->queue_device & 0xFFFFFFFF00000000ull) | (uint64_t)val;
        break;
    case VIRTIO_MMIO_QUEUE_DEVICE_HIGH:
        if (q) q->queue_device = (q->queue_device & 0x00000000FFFFFFFFull) | ((uint64_t)val << 32);
        break;
    default:
        break;
    }
}
