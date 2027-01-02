#ifndef RV64_H
#define RV64_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Standard QEMU virt-compatible physical memory map */
#define RV64_SYSCON_BASE     0x00100000ull
#define RV64_SYSCON_SIZE     0x00001000ull
#define RV64_RTC_BASE        0x00101000ull
#define RV64_RTC_SIZE        0x00001000ull
#define RV64_CLINT_BASE      0x02000000ull
#define RV64_CLINT_SIZE      0x00010000ull
#define RV64_PLIC_BASE       0x0C000000ull
#define RV64_PLIC_SIZE       0x00400000ull
#define RV64_UART_BASE       0x10000000ull
#define RV64_UART_SIZE       0x00000100ull
#define RV64_VIRTIO_BLK_BASE 0x10001000ull
#define RV64_VIRTIO_BLK_SIZE 0x00001000ull
#define RV64_MAX_VIRTIO_BLK  2u
#define RV64_VIRTIO_NET_BASE   0x10003000ull
#define RV64_VIRTIO_NET_SIZE   0x00001000ull
#define RV64_VIRTIO_INPUT_BASE 0x10004000ull
#define RV64_VIRTIO_INPUT_SIZE 0x00001000ull
#define RV64_MAX_VIRTIO_INPUT  2u
#define RV64_VIRTIO_GPU_BASE   0x10006000ull
#define RV64_VIRTIO_GPU_SIZE   0x00001000ull
#define RV64_GPU_MAX_RESOURCES 16u
#define RV64_GPU_MAX_BACKING   4096u
#define RV64_GPU_CURSOR_MAX    64u
#define RV64_FB_BASE           0x40000000ull
#define RV64_FB_DEFAULT_W      800u
#define RV64_FB_DEFAULT_H      600u
#define RV64_FB_SIZE           0x00400000ull /* 4 MiB (covers up to 1280x720x4 / 1024x768x4) */
#define RV64_RAM_BASE          0x80000000ull

/* PLIC interrupt source IDs */
#define RV64_IRQ_VIRTIO_BLK    1u
#define RV64_IRQ_VIRTIO_BLK2   2u
#define RV64_IRQ_VIRTIO_NET    3u
#define RV64_IRQ_VIRTIO_INPUT0 4u
#define RV64_IRQ_VIRTIO_INPUT1 5u
#define RV64_IRQ_VIRTIO_GPU    6u
#define RV64_IRQ_UART          10u
#define RV64_IRQ_RTC           11u
#define RV64_PLIC_NUM_IRQS   32u

/* Syscon magic values */
#define RV64_SYSCON_POWEROFF 0x5555u
#define RV64_SYSCON_REBOOT   0x7777u

/* UART FIFO capacities (powers of two) */
#define RV64_UART_RX_CAP     1024u
#define RV64_UART_TX_CAP     4096u

/* Direct-mapped pre-decoded instruction cache size (power of two) */
#ifndef RV64_DCACHE_SIZE
#define RV64_DCACHE_SIZE     65536u
#endif
#define RV64_DCACHE_MASK     (RV64_DCACHE_SIZE - 1u)

/* Pre-decoded instruction cache entry (32 bytes exact) */
typedef struct {
    uint64_t tag;   /* Full virtual PC */
    uint64_t imm;   /* Pre-decoded immediate, shift count, or branch/AUIPC target */
    uint32_t gen;   /* Matches cpu->icache_gen when valid */
    uint32_t raw;   /* Original 16/32-bit instruction (for trap tval & UOP_SLOW) */
    uint8_t  op;    /* Compact rv64_uop_t */
    uint8_t  rd;
    uint8_t  rs1;
    uint8_t  rs2;
    uint8_t  len;   /* 2 or 4 */
    uint8_t  priv;  /* cpu->priv at decode time */
    uint8_t  pad[2];
} rv64_dcache_entry_t;
/* Direct-mapped software TLB size (power of two) */
#define RV64_TLB_SIZE        2048u
#define RV64_TLB_MASK        (RV64_TLB_SIZE - 1u)

/* Branch prediction hints */
#if defined(__GNUC__) || defined(__clang__)
#define RV64_LIKELY(x)   __builtin_expect(!!(x), 1)
#define RV64_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define RV64_LIKELY(x)   (x)
#define RV64_UNLIKELY(x) (x)
#endif

/* Execution statuses */
typedef enum {
    RV64_STATUS_OK = 0,
    RV64_STATUS_WFI = 1,
    RV64_STATUS_POWEROFF = 2,
    RV64_STATUS_REBOOT = 3,
    RV64_STATUS_FAULT = 4,
    RV64_STATUS_JIT_REQ = 5
} rv64_status_t;

/* Privilege levels */
enum {
    RV64_PRIV_U = 0,
    RV64_PRIV_S = 1,
    RV64_PRIV_M = 3
};

/* mstatus / sstatus bit definitions (RV64) */
#define RV64_MSTATUS_SIE      (1ull << 1)
#define RV64_MSTATUS_MIE      (1ull << 3)
#define RV64_MSTATUS_SPIE     (1ull << 5)
#define RV64_MSTATUS_MPIE     (1ull << 7)
#define RV64_MSTATUS_SPP      (1ull << 8)
#define RV64_MSTATUS_MPP_SHFT 11
#define RV64_MSTATUS_MPP_MASK (3ull << 11)
#define RV64_MSTATUS_FS_SHFT  13
#define RV64_MSTATUS_FS_MASK  (3ull << 13)
#define RV64_MSTATUS_MPRV     (1ull << 17)
#define RV64_MSTATUS_SUM      (1ull << 18)
#define RV64_MSTATUS_MXR      (1ull << 19)
#define RV64_MSTATUS_UXL_MASK (3ull << 32)
#define RV64_MSTATUS_SXL_MASK (3ull << 34)
#define RV64_MSTATUS_SD       (1ull << 63)
#define RV64_SSTATUS_MASK     (RV64_MSTATUS_SIE | RV64_MSTATUS_SPIE | RV64_MSTATUS_SPP | \
                               RV64_MSTATUS_FS_MASK | RV64_MSTATUS_SUM | RV64_MSTATUS_MXR | \
                               RV64_MSTATUS_UXL_MASK | RV64_MSTATUS_SD)

/* mip / mie / sip / sie bit masks */
#define RV64_MIP_SSIP         (1ull << 1)
#define RV64_MIP_MSIP         (1ull << 3)
#define RV64_MIP_STIP         (1ull << 5)
#define RV64_MIP_MTIP         (1ull << 7)
#define RV64_MIP_SEIP         (1ull << 9)
#define RV64_MIP_MEIP         (1ull << 11)

/* Exception causes */
#define RV64_CAUSE_INSTR_MISALIGNED 0u
#define RV64_CAUSE_INSTR_ACCESS     1u
#define RV64_CAUSE_ILLEGAL_INSTR    2u
#define RV64_CAUSE_BREAKPOINT       3u
#define RV64_CAUSE_LOAD_MISALIGNED  4u
#define RV64_CAUSE_LOAD_ACCESS      5u
#define RV64_CAUSE_STORE_MISALIGNED 6u
#define RV64_CAUSE_STORE_ACCESS     7u
#define RV64_CAUSE_ECALL_U          8u
#define RV64_CAUSE_ECALL_S          9u
#define RV64_CAUSE_ECALL_M          11u
#define RV64_CAUSE_INSTR_PAGE_FAULT 12u
#define RV64_CAUSE_LOAD_PAGE_FAULT  13u
#define RV64_CAUSE_STORE_PAGE_FAULT 15u

#define RV64_CAUSE_IRQ_BIT          (1ull << 63)
#define RV64_CAUSE_SSI              1u
#define RV64_CAUSE_MSI              3u
#define RV64_CAUSE_STI              5u
#define RV64_CAUSE_MTI              7u
#define RV64_CAUSE_SEI              9u
#define RV64_CAUSE_MEI              11u

/* Memory access types for Sv39 translation */
typedef enum {
    RV64_ACC_FETCH = 0,
    RV64_ACC_LOAD  = 1,
    RV64_ACC_STORE = 2
} rv64_access_t;

/* Host UART TX callback */
typedef void (*rv64_uart_tx_cb)(void *userdata, uint8_t ch);

/* Pluggable virtio-blk sector backend */
typedef struct rv64_blk_backend {
    uint64_t capacity_sectors; /* 512-byte sectors */
    bool read_only;
    void *userdata;
    bool (*read)(void *ud, uint64_t sector, uint8_t *buf, uint32_t count);
    bool (*write)(void *ud, uint64_t sector, const uint8_t *buf, uint32_t count);
    bool (*flush)(void *ud);
} rv64_blk_backend_t;

/* TLB context permission bits (reuses entry.perm, zero struct growth) */
#define RV64_TLB_PERM_U       (1u << 0) /* eff_priv == U */
#define RV64_TLB_PERM_S       (1u << 1) /* eff_priv == S, SUM=0, MXR=0 */
#define RV64_TLB_PERM_S_SUM   (1u << 2) /* eff_priv == S, SUM=1, MXR=0 */
#define RV64_TLB_PERM_S_MXR   (1u << 3) /* eff_priv == S, SUM=0, MXR=1 */
#define RV64_TLB_PERM_S_SUMMX (1u << 4) /* eff_priv == S, SUM=1, MXR=1 */

/* Software TLB entry for fast RAM translations */
typedef struct {
    uint64_t vpn;      /* Virtual page number (va >> 12); ~0ULL = invalid */
    uint64_t paddr;    /* Physical page base address (pa & ~0xFFFULL) */
    uint8_t *host_ptr; /* Direct pointer into cpu->ram for this 4 KiB page */
    uint32_t gen;      /* Matches cpu->tlb_gen when valid */
    uint32_t perm;     /* Allowed RV64_TLB_PERM_* bitmask for this entry */
} rv64_tlb_entry_t;

/* SiFive PLIC state (2 contexts: 0=M-mode, 1=S-mode) */
typedef struct {
    uint32_t priority[RV64_PLIC_NUM_IRQS];
    uint32_t pending;     /* Live IRQ line state */
    uint32_t claimed;     /* In-service claimed IRQs */
    uint32_t enable[2];   /* Per-context enable bitmask */
    uint32_t threshold[2];
} rv64_plic_t;

/* 8250/16550 UART state */
typedef struct {
    uint8_t ier;
    uint8_t lcr;
    uint8_t mcr;
    uint8_t scr;
    uint8_t dll;
    uint8_t dlm;
    uint8_t fcr;
    bool thre_irq_pending;

    uint8_t rx_buf[RV64_UART_RX_CAP];
    uint32_t rx_head;
    uint32_t rx_tail;

    uint8_t tx_buf[RV64_UART_TX_CAP];
    uint32_t tx_head;
    uint32_t tx_tail;

    rv64_uart_tx_cb tx_cb;
    void *tx_userdata;
} rv64_uart_t;

/* Host virtio-net TX callback (receives raw Ethernet II frame without virtio_net_hdr) */
typedef void (*rv64_net_tx_cb)(void *userdata, const uint8_t *frame, uint32_t len);

#define RV64_NET_MAX_FRAME   1600u
#define RV64_NET_QUEUE_MAX   256u

typedef struct {
    uint32_t queue_num;
    uint32_t queue_ready;
    uint64_t queue_desc;
    uint64_t queue_driver;
    uint64_t queue_device;
    uint16_t last_avail_idx;
} rv64_virtio_queue_t;

/* Virtio-MMIO v2 network device state (queue 0 = RX, queue 1 = TX) */
typedef struct {
    bool attached;
    uint8_t mac[6];
    rv64_net_tx_cb tx_cb;
    void *tx_userdata;

    uint32_t device_features_sel;
    uint32_t driver_features[2];
    uint32_t driver_features_sel;
    uint32_t queue_sel;
    uint32_t interrupt_status;
    uint32_t status;
    uint32_t config_gen;
    rv64_virtio_queue_t queues[2];
} rv64_virtio_net_t;

/* Virtio-MMIO v2 input device state (slot 0 = keyboard, slot 1 = absolute tablet) */
#define RV64_INPUT_QUEUE_MAX 64u

typedef struct {
    bool attached;
    bool is_tablet;

    uint32_t device_features_sel;
    uint32_t driver_features[2];
    uint32_t driver_features_sel;
    uint32_t queue_sel;
    uint32_t interrupt_status;
    uint32_t status;
    uint32_t config_gen;
    uint8_t cfg_select;
    uint8_t cfg_subsel;
    rv64_virtio_queue_t queues[2]; /* 0 = eventq, 1 = statusq */
} rv64_virtio_input_t;

/* Virtio-GPU 2D backing entry (16 bytes) */
typedef struct {
    uint64_t addr;
    uint32_t len;
    uint32_t pad;
} rv64_gpu_backing_t;

/* Virtio-GPU 2D resource descriptor */
typedef struct {
    bool active;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t backing_start;
    uint32_t backing_count;
} rv64_gpu_resource_t;

/* Virtio-MMIO v2 GPU (2D) device state */
typedef struct {
    bool attached;
    rv64_gpu_backing_t *backing_pool;
    uint32_t backing_cap;
    uint32_t backing_used;

    uint32_t device_features_sel;
    uint32_t driver_features[2];
    uint32_t driver_features_sel;
    uint32_t queue_sel;
    uint32_t interrupt_status;
    uint32_t status;
    uint32_t config_gen;
    uint32_t events_read;

    uint32_t scanout_res_id;
    uint32_t scanout_x;
    uint32_t scanout_y;
    uint32_t scanout_w;
    uint32_t scanout_h;

    /* Hardware cursor overlay (cursorq, up to 64x64 RGBA) */
    uint8_t *cursor_rgba;
    bool cursor_visible;
    bool cursor_img_dirty;
    bool cursor_pos_dirty;
    uint32_t cursor_res_id;
    int32_t cursor_x;
    int32_t cursor_y;
    uint32_t cursor_hot_x;
    uint32_t cursor_hot_y;
    uint32_t cursor_w;
    uint32_t cursor_h;

    rv64_gpu_resource_t resources[RV64_GPU_MAX_RESOURCES];
    rv64_virtio_queue_t queues[2]; /* 0 = controlq, 1 = cursorq */
} rv64_virtio_gpu_t;

/* Virtio-MMIO v2 block device state */
typedef struct {
    bool attached;
    rv64_blk_backend_t backend;

    uint32_t device_features_sel;
    uint32_t driver_features[2];
    uint32_t driver_features_sel;
    uint32_t queue_sel;
    uint32_t queue_num;
    uint32_t queue_ready;
    uint32_t interrupt_status;
    uint32_t status;
    uint32_t config_gen;

    uint64_t queue_desc;
    uint64_t queue_driver;
    uint64_t queue_device;
    uint16_t last_avail_idx;
} rv64_virtio_blk_t;

/* Google Goldfish RTC state (compatible = "google,goldfish-rtc") */
typedef struct {
    bool enabled;
    uint64_t base_ns;       /* UNIX epoch nanoseconds when start_mtime was captured */
    uint64_t start_mtime;   /* cpu->mtime snapshot (10 MHz => 100 ns/tick) */
    uint64_t latched_ns;    /* High 32 bits latched on TIME_LOW read */
    uint64_t set_high;      /* Pending high 32 bits written to TIME_HIGH */
    uint64_t alarm_ns;
    bool alarm_armed;
    bool irq_enabled;
    bool irq_pending;
} rv64_rtc_t;

/* Main RV64IMAC CPU + machine state */
typedef struct rv64_state {
    uint64_t regs[32];
    uint64_t fregs[32]; /* NaN-boxed 32-bit F in bits [31:0], 64-bit D full width */
    uint32_t fcsr;      /* [4:0] fflags, [7:5] frm */
    uint64_t pc;
    uint32_t priv;

    /* Machine CSRs */
    uint64_t mstatus;
    uint64_t medeleg;
    uint64_t mideleg;
    uint64_t mie;
    uint64_t mtvec;
    uint64_t mcounteren;
    uint64_t mscratch;
    uint64_t mepc;
    uint64_t mcause;
    uint64_t mtval;
    uint64_t mip;
    uint64_t menvcfg;
    uint64_t pmpcfg[4];
    uint64_t pmpaddr[16];

    /* Supervisor CSRs */
    uint64_t stvec;
    uint64_t scounteren;
    uint64_t sscratch;
    uint64_t sepc;
    uint64_t scause;
    uint64_t stval;
    uint64_t senvcfg;
    uint64_t satp;

    /* Counters & CLINT */
    uint64_t cycle;
    uint64_t instret;
    uint64_t mtime;
    uint64_t mtimecmp;
    uint32_t msip;
    bool timer_enabled;

    /* Built-in SBI mode (intercepts S-mode ECALL directly when true) */
    bool use_builtin_sbi;
    uint64_t sbi_mtimecmp;
    bool sbi_timer_enabled;

    /* LR/SC reservation */
    uint64_t reservation_addr;
    bool reservation_valid;

    bool wfi;

    /* Backing RAM */
    uint8_t *ram;
    uint64_t ram_size;
    uint64_t ram_base;

    /* Software TLBs (O(1) flush via tlb_gen; perm bitmask avoids SUM/MXR flushes) */
    uint32_t tlb_gen;
    uint32_t icache_gen;   /* Kernel (S/M) decoded icache generation */
    uint32_t u_icache_gen; /* User (U) decoded icache generation (flushed on satp switch) */
    uint32_t i_tlb_perm;
    uint32_t d_tlb_perm;
    rv64_tlb_entry_t i_tlb[RV64_TLB_SIZE];
    rv64_tlb_entry_t r_tlb[RV64_TLB_SIZE];
    rv64_tlb_entry_t w_tlb[RV64_TLB_SIZE];

    /* Optional pre-decoded instruction cache (pointer-attached to avoid stack bloat) */
    rv64_dcache_entry_t *dcache;
    uint64_t last_ipage_vpn;
    uint8_t *last_ipage_ptr;
    uint32_t last_ipage_gen;
    uint32_t last_ipage_priv;

    /* Peripherals */
    rv64_plic_t plic;
    rv64_uart_t uart;
    rv64_rtc_t rtc;
    rv64_virtio_blk_t blk[RV64_MAX_VIRTIO_BLK];
    rv64_virtio_net_t net;
    rv64_virtio_input_t input[RV64_MAX_VIRTIO_INPUT];
    rv64_virtio_gpu_t gpu;

    /* Optional linear framebuffer (simple-framebuffer, a8r8g8b8) */
    uint8_t *fb;
    uint64_t fb_size;
    uint32_t fb_width;
    uint32_t fb_height;
    bool fb_dirty;

/* Phase 3B JIT fast tag table (BSS, 0 B in .wasm) */
#define RV64_JIT_TAB_SIZE 512u
#define RV64_JIT_TAB_MASK (RV64_JIT_TAB_SIZE - 1u)
enum { RV64_JIT_COLD = 0, RV64_JIT_COMPILED = 1, RV64_JIT_BLACKLIST = 2 };

/* Status / fault reporting */
    rv64_status_t status;
    uint64_t fault_pc;
    uint64_t fault_cause;
    uint64_t fault_tval;
    bool jit_enabled;
    uint64_t jit_hot_pc;
    uint32_t jit_k_gen;
    uint32_t jit_flush_vaddr_seq;
    uint64_t jit_last_flush_vpn;
    uint64_t jit_tab_pc[RV64_JIT_TAB_SIZE];
    uint16_t jit_hot_hits[RV64_JIT_TAB_SIZE];
    uint8_t  jit_tab_state[RV64_JIT_TAB_SIZE];
#ifdef RV64_TAILCALL
    uint32_t tc_rem_base;
#endif

#ifdef RV64_PROFILE
    struct {
        uint64_t dcache_hits;
        uint64_t dcache_misses;
        uint64_t dcache_miss_gen;
        uint64_t dcache_miss_priv;
        uint64_t dcache_miss_tag;
        uint64_t ipage_fast_hits;
        uint64_t itlb_hits;
        uint64_t itlb_misses;
        uint64_t rtlb_hits;
        uint64_t rtlb_misses;
        uint64_t wtlb_hits;
        uint64_t wtlb_misses;
        uint64_t pt_walks_fetch;
        uint64_t pt_walks_load;
        uint64_t pt_walks_store;
        uint64_t tlb_flush_all;
        uint64_t tlb_flush_all_satp;
        uint64_t tlb_flush_all_sfence;
        uint64_t tlb_flush_all_mret;
        uint64_t tlb_flush_vaddr;
        uint64_t tlb_flush_vaddr_icache;
        uint64_t sfence_asid_nonzero;
        uint64_t icache_flush_fencei;
        uint64_t trap_count;
        uint64_t irq_count;
        uint64_t sret_count;
        uint64_t mret_count;
        uint64_t ecall_sbi_count;
        uint64_t res_check_active;
        uint64_t uop_hist[64];
        uint64_t slow_opcode_hist[128];
        uint64_t slow_m64_hist[8];
        uint64_t slow_m32_hist[8];
        uint64_t slow_amo_hist[32];
        uint64_t slow_csr_count;
        uint64_t irq_poll_calls;
        uint64_t irq_poll_pending;
    } prof;
#endif
} rv64_state_t;

/* Freestanding memory helpers */
static inline void rv64_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0;
}

static inline void rv64_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

/* Fast little-endian unaligned loads/stores (single instruction on LE x86-64/wasm32) */
static inline uint64_t rv64_ld_le(const uint8_t *p, uint32_t size) {
    uint16_t h;
    uint32_t w;
    uint64_t d;
    switch (size) {
    case 1: return p[0];
    case 2: __builtin_memcpy(&h, p, 2); return h;
    case 4: __builtin_memcpy(&w, p, 4); return w;
    case 8: __builtin_memcpy(&d, p, 8); return d;
    default: return 0;
    }
}

static inline void rv64_st_le(uint8_t *p, uint32_t size, uint64_t val) {
    switch (size) {
    case 1: p[0] = (uint8_t)val; break;
    case 2: { uint16_t h = (uint16_t)val; __builtin_memcpy(p, &h, 2); break; }
    case 4: { uint32_t w = (uint32_t)val; __builtin_memcpy(p, &w, 4); break; }
    case 8: { __builtin_memcpy(p, &val, 8); break; }
    default: break;
    }
}

static inline uint8_t *rv64_tlb_lookup_fast(const rv64_tlb_entry_t *tbl, uint32_t gen,
                                            uint32_t perm_bit, uint64_t vaddr,
                                            uint64_t *paddr_page_out) {
    uint64_t vpn = vaddr >> 12u;
    const rv64_tlb_entry_t *ent = &tbl[vpn & RV64_TLB_MASK];
    if (RV64_LIKELY((((ent->vpn ^ vpn) | (uint64_t)(ent->gen ^ gen)) == 0ull) &&
                    ((ent->perm & perm_bit) != 0u))) {
        if (paddr_page_out) *paddr_page_out = ent->paddr;
        return ent->host_ptr + (vaddr & 0xFFFull);
    }
    return NULL;
}

/* Public emulator API */
void rv64_init(rv64_state_t *cpu, uint8_t *ram, uint64_t ram_size, uint64_t ram_base);
void rv64_reset(rv64_state_t *cpu, uint64_t start_pc, uint64_t dtb_addr, bool use_builtin_sbi);
void rv64_set_uart_tx_callback(rv64_state_t *cpu, rv64_uart_tx_cb cb, void *userdata);
void rv64_attach_dcache(rv64_state_t *cpu, rv64_dcache_entry_t *buf);
void rv64_icache_flush(rv64_state_t *cpu);
void rv64_attach_blk(rv64_state_t *cpu, const rv64_blk_backend_t *backend);
void rv64_attach_blk_slot(rv64_state_t *cpu, uint32_t slot, const rv64_blk_backend_t *backend);
void rv64_attach_net(rv64_state_t *cpu, const uint8_t *mac, rv64_net_tx_cb tx_cb, void *userdata);
bool rv64_net_push_rx(rv64_state_t *cpu, const uint8_t *frame, uint32_t len);
void rv64_attach_input(rv64_state_t *cpu, uint32_t slot, bool is_tablet);
bool rv64_input_push_event(rv64_state_t *cpu, uint32_t slot, uint16_t type, uint16_t code, uint32_t value);
void rv64_attach_fb(rv64_state_t *cpu, uint8_t *fb, uint64_t size, uint32_t width, uint32_t height);
void rv64_rtc_set_ns(rv64_state_t *cpu, uint64_t epoch_ns);
bool rv64_uart_push_rx(rv64_state_t *cpu, uint8_t ch);
uint32_t rv64_uart_pop_tx(rv64_state_t *cpu, uint8_t *out, uint32_t max_len);
void rv64_advance_timer(rv64_state_t *cpu, uint64_t elapsed_ticks);
bool rv64_load_bytes(rv64_state_t *cpu, uint64_t addr, const uint8_t *data, uint64_t len);
rv64_status_t rv64_run(rv64_state_t *cpu, uint32_t max_instructions);

/* Internal MMU / TLB interface */
void rv64_update_mmu_perm(rv64_state_t *cpu);
void rv64_tlb_flush_all(rv64_state_t *cpu);
void rv64_tlb_flush_satp(rv64_state_t *cpu);
void rv64_tlb_flush_asid(rv64_state_t *cpu);
void rv64_tlb_flush_vaddr(rv64_state_t *cpu, uint64_t vaddr);
bool rv64_translate(rv64_state_t *cpu, uint64_t vaddr, rv64_access_t acc,
                    uint64_t *paddr_out, uint64_t *cause_out);
bool rv64_vread(rv64_state_t *cpu, uint64_t vaddr, uint32_t size, uint64_t *out, uint64_t *cause_out);
bool rv64_vwrite(rv64_state_t *cpu, uint64_t vaddr, uint32_t size, uint64_t val, uint64_t *cause_out);
bool rv64_vfetch16(rv64_state_t *cpu, uint64_t vaddr, uint16_t *out, uint64_t *cause_out);

/* Internal physical bus interface */
bool rv64_phys_read(rv64_state_t *cpu, uint64_t paddr, uint32_t size, uint64_t *out);
bool rv64_phys_write(rv64_state_t *cpu, uint64_t paddr, uint32_t size, uint64_t val);
uint8_t *rv64_ram_ptr(rv64_state_t *cpu, uint64_t paddr, uint64_t len);

/* Internal PLIC interface */
void rv64_plic_reset(rv64_state_t *cpu);
void rv64_plic_set_irq(rv64_state_t *cpu, uint32_t irq, bool level);
void rv64_plic_update(rv64_state_t *cpu);
uint32_t rv64_plic_read(rv64_state_t *cpu, uint32_t offset);
void rv64_plic_write(rv64_state_t *cpu, uint32_t offset, uint32_t val);

/* Internal UART interface */
void rv64_uart_reset(rv64_state_t *cpu);
void rv64_uart_update_irq(rv64_state_t *cpu);
uint32_t rv64_uart_read(rv64_state_t *cpu, uint32_t offset);
void rv64_uart_write(rv64_state_t *cpu, uint32_t offset, uint8_t val);

/* Internal Virtio-MMIO v2 blk interface */
void rv64_virtio_blk_reset(rv64_state_t *cpu, uint32_t slot);
void rv64_virtio_blk_reset_all(rv64_state_t *cpu);
uint32_t rv64_virtio_blk_read(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size);
void rv64_virtio_blk_write(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size, uint32_t val);

/* Internal Virtio-MMIO v2 net interface */
void rv64_virtio_net_reset(rv64_state_t *cpu);
uint32_t rv64_virtio_net_read(rv64_state_t *cpu, uint32_t offset, uint32_t size);
void rv64_virtio_net_write(rv64_state_t *cpu, uint32_t offset, uint32_t size, uint32_t val);

/* Internal Virtio-MMIO v2 input interface */
void rv64_virtio_input_reset(rv64_state_t *cpu, uint32_t slot);
void rv64_virtio_input_reset_all(rv64_state_t *cpu);
uint32_t rv64_virtio_input_read(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size);
void rv64_virtio_input_write(rv64_state_t *cpu, uint32_t slot, uint32_t offset, uint32_t size, uint32_t val);

/* Virtio-MMIO v2 GPU (2D) interface */
void rv64_attach_gpu(rv64_state_t *cpu, rv64_gpu_backing_t *pool, uint32_t cap);
void rv64_attach_gpu_cursor(rv64_state_t *cpu, uint8_t *cursor_rgba);
void rv64_virtio_gpu_reset(rv64_state_t *cpu);
uint32_t rv64_virtio_gpu_read(rv64_state_t *cpu, uint32_t offset, uint32_t size);
void rv64_virtio_gpu_write(rv64_state_t *cpu, uint32_t offset, uint32_t size, uint32_t val);

/* Internal Goldfish RTC interface */
void rv64_rtc_reset(rv64_state_t *cpu);
void rv64_rtc_update_irq(rv64_state_t *cpu);

/* Internal built-in SBI handler */
void rv64_sbi_handle_ecall(rv64_state_t *cpu);

/* Internal RV64F / RV64D floating-point executor (returns false on illegal instruction) */
bool rv64_exec_fp_load(rv64_state_t *cpu, uint32_t insn, uint64_t pc, uint64_t *cause_out, uint64_t *tval_out, bool *trapped);
bool rv64_exec_fp_store(rv64_state_t *cpu, uint32_t insn, uint64_t pc, uint64_t *cause_out, uint64_t *tval_out, bool *trapped);
bool rv64_exec_fp_fma(rv64_state_t *cpu, uint32_t insn, uint32_t opcode);
bool rv64_exec_fp_op(rv64_state_t *cpu, uint32_t insn);

#ifdef __cplusplus
}
#endif

#endif /* RV64_H */
