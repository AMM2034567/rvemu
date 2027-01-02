#include "rv64.h"

extern unsigned char __heap_base;

#define WASM_EXPORT(name) __attribute__((export_name(name)))
#define WASM_IMPORT(mod, name) __attribute__((import_module(mod), import_name(name)))
#define WASM_PAGE_SIZE 65536u

/* JS host callbacks backing dual virtio-blk slots (0=/dev/vda, 1=/dev/vdb) */
WASM_IMPORT("env", "host_blk_read")
extern int host_blk_read(uint32_t slot, uint32_t sector_lo, uint32_t sector_hi, uint32_t dst_ptr, uint32_t count);

WASM_IMPORT("env", "host_blk_write")
extern int host_blk_write(uint32_t slot, uint32_t sector_lo, uint32_t sector_hi, uint32_t src_ptr, uint32_t count);

WASM_IMPORT("env", "host_net_tx")
extern void host_net_tx(uint32_t ptr, uint32_t len);

static rv64_state_t g_cpu;
static rv64_dcache_entry_t g_dcache[RV64_DCACHE_SIZE];
static rv64_gpu_backing_t g_gpu_backing[RV64_GPU_MAX_BACKING];
static uint8_t g_gpu_cursor[RV64_GPU_CURSOR_MAX * RV64_GPU_CURSOR_MAX * 4u];
static uint8_t *g_ram = 0;
static uint64_t g_ram_size = 0;
static uint8_t *g_fb = 0;
static uint8_t g_tx_scratch[RV64_UART_TX_CAP];
static uint8_t g_net_rx_scratch[RV64_NET_MAX_FRAME];

static uint32_t align_up(uint32_t val, uint32_t align) {
    return (val + align - 1u) & ~(align - 1u);
}

static bool wasm_blk_read(void *ud, uint64_t sector, uint8_t *buf, uint32_t count) {
    uint32_t slot = (uint32_t)(uintptr_t)ud;
    return host_blk_read(slot, (uint32_t)sector, (uint32_t)(sector >> 32),
                         (uint32_t)(uintptr_t)buf, count) != 0;
}

static bool wasm_blk_write(void *ud, uint64_t sector, const uint8_t *buf, uint32_t count) {
    uint32_t slot = (uint32_t)(uintptr_t)ud;
    return host_blk_write(slot, (uint32_t)sector, (uint32_t)(sector >> 32),
                          (uint32_t)(uintptr_t)buf, count) != 0;
}

static bool wasm_blk_flush(void *ud) {
    (void)ud;
    return true;
}

WASM_EXPORT("emu_init")
int emu_init(uint32_t ram_size_bytes) {
    if (ram_size_bytes < 1024u * 1024u) return 0;

    uint32_t ram_offset = align_up((uint32_t)(uintptr_t)&__heap_base, 16u);
    uint32_t fb_offset = align_up(ram_offset + ram_size_bytes, 16u);
    uint64_t needed_bytes = (uint64_t)fb_offset + RV64_FB_SIZE;
    uint64_t needed_pages = (needed_bytes + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE;

    size_t cur_pages = __builtin_wasm_memory_size(0);
    if (needed_pages > cur_pages) {
        size_t grow = (size_t)(needed_pages - cur_pages);
        if (__builtin_wasm_memory_grow(0, grow) == (size_t)-1) return 0;
    }

    g_ram = (uint8_t *)(uintptr_t)ram_offset;
    g_ram_size = (uint64_t)ram_size_bytes;
    g_fb = (uint8_t *)(uintptr_t)fb_offset;
    rv64_memzero(g_ram, (size_t)g_ram_size);
    rv64_memzero(g_fb, (size_t)RV64_FB_SIZE);
    rv64_init(&g_cpu, g_ram, g_ram_size, RV64_RAM_BASE);
    rv64_attach_dcache(&g_cpu, g_dcache);
    rv64_attach_fb(&g_cpu, g_fb, RV64_FB_SIZE, RV64_FB_DEFAULT_W, RV64_FB_DEFAULT_H);
    return 1;
}

WASM_EXPORT("emu_disk_attach_slot")
void emu_disk_attach_slot(uint32_t slot, uint32_t sectors_lo, uint32_t sectors_hi, int read_only) {
    if (slot >= RV64_MAX_VIRTIO_BLK) return;
    uint64_t sectors = (uint64_t)sectors_lo | ((uint64_t)sectors_hi << 32);
    if (sectors == 0) {
        rv64_attach_blk_slot(&g_cpu, slot, NULL);
        return;
    }
    rv64_blk_backend_t be = {
        .capacity_sectors = sectors,
        .read_only = read_only != 0,
        .userdata = (void *)(uintptr_t)slot,
        .read = wasm_blk_read,
        .write = wasm_blk_write,
        .flush = wasm_blk_flush,
    };
    rv64_attach_blk_slot(&g_cpu, slot, &be);
}

WASM_EXPORT("emu_disk_attach")
void emu_disk_attach(uint32_t sectors_lo, uint32_t sectors_hi, int read_only) {
    emu_disk_attach_slot(0u, sectors_lo, sectors_hi, read_only);
}

static void wasm_net_tx(void *ud, const uint8_t *frame, uint32_t len) {
    (void)ud;
    host_net_tx((uint32_t)(uintptr_t)frame, len);
}

WASM_EXPORT("emu_net_attach")
void emu_net_attach(int enabled) {
    if (enabled) {
        rv64_attach_net(&g_cpu, NULL, wasm_net_tx, NULL);
    } else {
        rv64_attach_net(&g_cpu, NULL, NULL, NULL);
    }
}

WASM_EXPORT("emu_net_rx_ptr")
uint32_t emu_net_rx_ptr(void) { return (uint32_t)(uintptr_t)g_net_rx_scratch; }

WASM_EXPORT("emu_net_push_rx")
int emu_net_push_rx(uint32_t len) {
    return rv64_net_push_rx(&g_cpu, g_net_rx_scratch, len) ? 1 : 0;
}

WASM_EXPORT("emu_fb_ptr")
uint32_t emu_fb_ptr(void) { return (uint32_t)(uintptr_t)g_fb; }

WASM_EXPORT("emu_fb_width")
uint32_t emu_fb_width(void) { return g_cpu.fb_width; }

WASM_EXPORT("emu_fb_height")
uint32_t emu_fb_height(void) { return g_cpu.fb_height; }

WASM_EXPORT("emu_fb_stride")
uint32_t emu_fb_stride(void) { return g_cpu.fb_width * 4u; }

WASM_EXPORT("emu_fb_set_mode")
void emu_fb_set_mode(uint32_t width, uint32_t height) {
    if (!g_fb) return;
    uint64_t need = (uint64_t)width * (uint64_t)height * 4ull;
    if (width == 0 || height == 0 || need > RV64_FB_SIZE) return;
    g_cpu.fb_width = width;
    g_cpu.fb_height = height;
    rv64_memzero(g_fb, (size_t)RV64_FB_SIZE);
    g_cpu.fb_dirty = true;
}

WASM_EXPORT("emu_fb_take_dirty")
int emu_fb_take_dirty(void) {
    if (!g_cpu.fb_dirty) return 0;
    g_cpu.fb_dirty = false;
    return 1;
}

WASM_EXPORT("emu_input_attach")
void emu_input_attach(int enabled) {
    if (enabled) {
        rv64_attach_input(&g_cpu, 0u, false); /* slot 0: keyboard */
        rv64_attach_input(&g_cpu, 1u, true);  /* slot 1: absolute tablet/mouse */
    } else {
        g_cpu.input[0].attached = false;
        g_cpu.input[1].attached = false;
    }
}

WASM_EXPORT("emu_input_push")
int emu_input_push(uint32_t slot, uint32_t type, uint32_t code, uint32_t value) {
    return rv64_input_push_event(&g_cpu, slot, (uint16_t)type, (uint16_t)code, value) ? 1 : 0;
}

WASM_EXPORT("emu_gpu_attach")
void emu_gpu_attach(int enabled) {
    if (enabled) {
        rv64_attach_gpu(&g_cpu, g_gpu_backing, RV64_GPU_MAX_BACKING);
        rv64_attach_gpu_cursor(&g_cpu, g_gpu_cursor);
    } else {
        rv64_attach_gpu(&g_cpu, NULL, 0u);
        rv64_attach_gpu_cursor(&g_cpu, NULL);
    }
}

WASM_EXPORT("emu_gpu_active")
int emu_gpu_active(void) {
    return (g_cpu.gpu.attached && g_cpu.gpu.scanout_res_id != 0u) ? 1 : 0;
}

WASM_EXPORT("emu_gpu_cursor_ptr")
uint32_t emu_gpu_cursor_ptr(void) { return (uint32_t)(uintptr_t)g_gpu_cursor; }

WASM_EXPORT("emu_gpu_cursor_take_img_dirty")
int emu_gpu_cursor_take_img_dirty(void) {
    if (!g_cpu.gpu.cursor_img_dirty) return 0;
    g_cpu.gpu.cursor_img_dirty = false;
    return 1;
}

WASM_EXPORT("emu_gpu_cursor_take_pos_dirty")
int emu_gpu_cursor_take_pos_dirty(void) {
    if (!g_cpu.gpu.cursor_pos_dirty) return 0;
    g_cpu.gpu.cursor_pos_dirty = false;
    return 1;
}

WASM_EXPORT("emu_gpu_cursor_visible")
int emu_gpu_cursor_visible(void) { return g_cpu.gpu.cursor_visible ? 1 : 0; }

WASM_EXPORT("emu_gpu_cursor_w")
uint32_t emu_gpu_cursor_w(void) { return g_cpu.gpu.cursor_w; }

WASM_EXPORT("emu_gpu_cursor_h")
uint32_t emu_gpu_cursor_h(void) { return g_cpu.gpu.cursor_h; }

WASM_EXPORT("emu_gpu_cursor_hot_x")
uint32_t emu_gpu_cursor_hot_x(void) { return g_cpu.gpu.cursor_hot_x; }

WASM_EXPORT("emu_gpu_cursor_hot_y")
uint32_t emu_gpu_cursor_hot_y(void) { return g_cpu.gpu.cursor_hot_y; }

WASM_EXPORT("emu_gpu_cursor_x")
int32_t emu_gpu_cursor_x(void) { return g_cpu.gpu.cursor_x; }

WASM_EXPORT("emu_gpu_cursor_y")
int32_t emu_gpu_cursor_y(void) { return g_cpu.gpu.cursor_y; }

WASM_EXPORT("emu_rtc_set_ns")
void emu_rtc_set_ns(uint32_t ns_lo, uint32_t ns_hi) {
    uint64_t epoch_ns = (uint64_t)ns_lo | ((uint64_t)ns_hi << 32);
    rv64_rtc_set_ns(&g_cpu, epoch_ns);
}

WASM_EXPORT("emu_ram_ptr")
uint32_t emu_ram_ptr(void) { return (uint32_t)(uintptr_t)g_ram; }

WASM_EXPORT("emu_ram_size")
uint32_t emu_ram_size(void) { return (uint32_t)g_ram_size; }

WASM_EXPORT("emu_reset")
void emu_reset(uint32_t start_pc_lo, uint32_t start_pc_hi,
               uint32_t dtb_lo, uint32_t dtb_hi, int use_builtin_sbi) {
    uint64_t start_pc = (uint64_t)start_pc_lo | ((uint64_t)start_pc_hi << 32);
    uint64_t dtb_addr = (uint64_t)dtb_lo | ((uint64_t)dtb_hi << 32);
    rv64_reset(&g_cpu, start_pc, dtb_addr, use_builtin_sbi != 0);
}

WASM_EXPORT("emu_uart_push")
int emu_uart_push(uint32_t ch) {
    return rv64_uart_push_rx(&g_cpu, (uint8_t)(ch & 0xFFu)) ? 1 : 0;
}

WASM_EXPORT("emu_tx_ptr")
uint32_t emu_tx_ptr(void) { return (uint32_t)(uintptr_t)g_tx_scratch; }

WASM_EXPORT("emu_uart_drain_tx")
uint32_t emu_uart_drain_tx(uint32_t max_len) {
    if (max_len > RV64_UART_TX_CAP) max_len = RV64_UART_TX_CAP;
    return rv64_uart_pop_tx(&g_cpu, g_tx_scratch, max_len);
}

WASM_EXPORT("emu_advance_timer")
void emu_advance_timer(uint32_t elapsed_ticks) {
    rv64_advance_timer(&g_cpu, (uint64_t)elapsed_ticks);
}

WASM_EXPORT("emu_run")
int emu_run(uint32_t max_instructions) {
    return (int)rv64_run(&g_cpu, max_instructions);
}

WASM_EXPORT("emu_get_pc")
uint32_t emu_get_pc(void) { return (uint32_t)(g_cpu.pc & 0xFFFFFFFFull); }

WASM_EXPORT("emu_get_pc_hi")
uint32_t emu_get_pc_hi(void) { return (uint32_t)(g_cpu.pc >> 32); }

WASM_EXPORT("emu_get_instret_lo")
uint32_t emu_get_instret_lo(void) { return (uint32_t)(g_cpu.instret & 0xFFFFFFFFull); }

WASM_EXPORT("emu_get_instret_hi")
uint32_t emu_get_instret_hi(void) { return (uint32_t)(g_cpu.instret >> 32); }

WASM_EXPORT("emu_get_fault_cause")
uint32_t emu_get_fault_cause(void) { return (uint32_t)(g_cpu.fault_cause & 0xFFFFFFFFull); }

WASM_EXPORT("emu_get_fault_tval")
uint32_t emu_get_fault_tval(void) { return (uint32_t)(g_cpu.fault_tval & 0xFFFFFFFFull); }

/* Stage 4B Arena Hub tables (BSS, 0 B in .wasm) */
typedef struct {
    uint32_t pc_lo;
    uint32_t pc_hi;
    uint16_t arena_slot; /* 0 = empty, 1..MAX_ARENAS */
    uint16_t entry_idx;
    uint32_t epoch;
} rv64_arena_ht_t;

static rv64_arena_ht_t g_arena_ht[65536u];
static uint16_t g_arena_miss_hits[4096u];

/* --- Self-describing ABI table for pure-JS Wasm JIT (web/jit.js & web/jit_arena.js) --- */
static uint32_t g_jit_abi[36];

WASM_EXPORT("emu_jit_abi_ptr")
uint32_t emu_jit_abi_ptr(void) {
    g_jit_abi[0]  = (uint32_t)(uintptr_t)&g_cpu;
    g_jit_abi[1]  = (uint32_t)offsetof(rv64_state_t, regs);
    g_jit_abi[2]  = (uint32_t)offsetof(rv64_state_t, pc);
    g_jit_abi[3]  = (uint32_t)offsetof(rv64_state_t, priv);
    g_jit_abi[4]  = (uint32_t)offsetof(rv64_state_t, instret);
    g_jit_abi[5]  = (uint32_t)offsetof(rv64_state_t, cycle);
    g_jit_abi[6]  = (uint32_t)offsetof(rv64_state_t, mip);
    g_jit_abi[7]  = (uint32_t)offsetof(rv64_state_t, mie);
    g_jit_abi[8]  = (uint32_t)offsetof(rv64_state_t, reservation_valid);
    g_jit_abi[9]  = (uint32_t)offsetof(rv64_state_t, tlb_gen);
    g_jit_abi[10] = (uint32_t)offsetof(rv64_state_t, icache_gen);
    g_jit_abi[11] = (uint32_t)offsetof(rv64_state_t, u_icache_gen);
    g_jit_abi[12] = (uint32_t)offsetof(rv64_state_t, i_tlb_perm);
    g_jit_abi[13] = (uint32_t)offsetof(rv64_state_t, d_tlb_perm);
    g_jit_abi[14] = (uint32_t)offsetof(rv64_state_t, i_tlb);
    g_jit_abi[15] = (uint32_t)offsetof(rv64_state_t, r_tlb);
    g_jit_abi[16] = (uint32_t)offsetof(rv64_state_t, w_tlb);
    g_jit_abi[17] = (uint32_t)sizeof(rv64_tlb_entry_t);
    g_jit_abi[18] = (uint32_t)offsetof(rv64_tlb_entry_t, vpn);
    g_jit_abi[19] = (uint32_t)offsetof(rv64_tlb_entry_t, paddr);
    g_jit_abi[20] = (uint32_t)offsetof(rv64_tlb_entry_t, host_ptr);
    g_jit_abi[21] = (uint32_t)offsetof(rv64_tlb_entry_t, gen);
    g_jit_abi[22] = (uint32_t)offsetof(rv64_tlb_entry_t, perm);
    g_jit_abi[23] = (uint32_t)RV64_TLB_MASK;
    g_jit_abi[24] = (uint32_t)offsetof(rv64_state_t, jit_hot_pc);
    g_jit_abi[25] = (uint32_t)offsetof(rv64_state_t, status);
    g_jit_abi[26] = (uint32_t)offsetof(rv64_state_t, jit_k_gen);
    g_jit_abi[27] = (uint32_t)offsetof(rv64_state_t, jit_flush_vaddr_seq);
    g_jit_abi[28] = (uint32_t)offsetof(rv64_state_t, jit_last_flush_vpn);
    g_jit_abi[29] = (uint32_t)offsetof(rv64_state_t, jit_tab_pc);
    g_jit_abi[30] = (uint32_t)offsetof(rv64_state_t, jit_tab_state);
    g_jit_abi[31] = (uint32_t)RV64_JIT_TAB_MASK;
    g_jit_abi[32] = (uint32_t)offsetof(rv64_state_t, satp);
    g_jit_abi[33] = (uint32_t)(uintptr_t)g_arena_ht;
    g_jit_abi[34] = (uint32_t)(uintptr_t)g_arena_miss_hits;
    g_jit_abi[35] = 65535u;
    return (uint32_t)(uintptr_t)g_jit_abi;
}

WASM_EXPORT("emu_jit_set_enabled")
void emu_jit_set_enabled(int enabled) {
    g_cpu.jit_enabled = (enabled != 0);
    if (!enabled) {
        rv64_memzero(g_cpu.jit_hot_hits, sizeof(g_cpu.jit_hot_hits));
        rv64_memzero(g_cpu.jit_tab_state, sizeof(g_cpu.jit_tab_state));
    }
}

WASM_EXPORT("emu_jit_clear_status")
void emu_jit_clear_status(void) {
    if (g_cpu.status == RV64_STATUS_JIT_REQ) {
        g_cpu.status = RV64_STATUS_OK;
    }
}
