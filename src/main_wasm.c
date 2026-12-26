#include "rv32emu.h"

/* Provided by wasm-ld marking the first free address after static data/stack. */
extern unsigned char __heap_base;

#define WASM_EXPORT(name) __attribute__((export_name(name)))
#define WASM_PAGE_SIZE    65536u

static rv32_state_t g_cpu;
static uint8_t *g_ram = 0;
static uint32_t g_ram_size = 0;

/* Scratch buffer in static memory so JS can pull UART TX or push images cleanly. */
static uint8_t g_tx_scratch[RV32_UART_TX_CAP];

static uint32_t align_up(uint32_t val, uint32_t align) {
    return (val + align - 1u) & ~(align - 1u);
}

/*
 * Allocate guest RAM inside linear memory after __heap_base and grow Wasm memory
 * if necessary. Returns 1 on success, 0 on failure.
 */
WASM_EXPORT("emu_init")
int emu_init(uint32_t ram_size_bytes) {
    if (ram_size_bytes < 65536u) {
        return 0;
    }

    uint32_t ram_offset = align_up((uint32_t)(uintptr_t)&__heap_base, 16u);
    uint64_t needed_bytes = (uint64_t)ram_offset + (uint64_t)ram_size_bytes;
    uint64_t needed_pages = (needed_bytes + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE;

    size_t cur_pages = __builtin_wasm_memory_size(0);
    if (needed_pages > cur_pages) {
        size_t grow = (size_t)(needed_pages - cur_pages);
        if (__builtin_wasm_memory_grow(0, grow) == (size_t)-1) {
            return 0;
        }
    }

    g_ram = (uint8_t *)(uintptr_t)ram_offset;
    g_ram_size = ram_size_bytes;

    /* Zero guest RAM */
    for (uint32_t i = 0; i < g_ram_size; ++i) {
        g_ram[i] = 0;
    }

    rv32_init(&g_cpu, g_ram, g_ram_size, RV32_RAM_BASE);
    return 1;
}

WASM_EXPORT("emu_ram_ptr")
uint32_t emu_ram_ptr(void) {
    return (uint32_t)(uintptr_t)g_ram;
}

WASM_EXPORT("emu_ram_size")
uint32_t emu_ram_size(void) {
    return g_ram_size;
}

WASM_EXPORT("emu_reset")
void emu_reset(uint32_t start_pc, uint32_t dtb_addr) {
    rv32_reset(&g_cpu, start_pc, dtb_addr);
}

WASM_EXPORT("emu_uart_push")
int emu_uart_push(uint32_t ch) {
    return rv32_uart_push_rx(&g_cpu, (uint8_t)(ch & 0xFFu)) ? 1 : 0;
}

WASM_EXPORT("emu_tx_ptr")
uint32_t emu_tx_ptr(void) {
    return (uint32_t)(uintptr_t)g_tx_scratch;
}

WASM_EXPORT("emu_uart_drain_tx")
uint32_t emu_uart_drain_tx(uint32_t max_len) {
    if (max_len > RV32_UART_TX_CAP) {
        max_len = RV32_UART_TX_CAP;
    }
    return rv32_uart_pop_tx(&g_cpu, g_tx_scratch, max_len);
}

WASM_EXPORT("emu_advance_timer")
void emu_advance_timer(uint32_t elapsed_ticks) {
    rv32_advance_timer(&g_cpu, (uint64_t)elapsed_ticks);
}

WASM_EXPORT("emu_run")
int emu_run(uint32_t max_instructions) {
    return (int)rv32_run(&g_cpu, max_instructions);
}

WASM_EXPORT("emu_get_pc")
uint32_t emu_get_pc(void) {
    return g_cpu.pc;
}

WASM_EXPORT("emu_get_instret_lo")
uint32_t emu_get_instret_lo(void) {
    return (uint32_t)(g_cpu.instret & 0xFFFFFFFFu);
}

WASM_EXPORT("emu_get_instret_hi")
uint32_t emu_get_instret_hi(void) {
    return (uint32_t)(g_cpu.instret >> 32);
}

WASM_EXPORT("emu_get_fault_cause")
uint32_t emu_get_fault_cause(void) {
    return g_cpu.fault_cause;
}

WASM_EXPORT("emu_get_fault_tval")
uint32_t emu_get_fault_tval(void) {
    return g_cpu.fault_tval;
}
