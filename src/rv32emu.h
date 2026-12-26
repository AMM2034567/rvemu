#ifndef RV32EMU_H
#define RV32EMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Standard physical memory map (compatible with mini-rv32ima Linux DTBs). */
#define RV32_RAM_BASE        0x80000000u
#define RV32_UART_BASE       0x10000000u
#define RV32_UART_SIZE       0x00000100u
#define RV32_CLINT_BASE      0x11000000u
#define RV32_CLINT_SIZE      0x00010000u
#define RV32_SYSCON_BASE     0x11100000u
#define RV32_SYSCON_SIZE     0x00000010u

/* Syscon magic values written by Linux syscon-poweroff / syscon-reboot. */
#define RV32_SYSCON_POWEROFF 0x5555u
#define RV32_SYSCON_REBOOT   0x7777u

/* UART RX/TX ring buffer sizes (must be powers of two). */
#define RV32_UART_RX_CAP     1024u
#define RV32_UART_TX_CAP     4096u

/* Execution status returned by rv32_run(). */
typedef enum {
    RV32_STATUS_OK = 0,       /* Completed budget normally */
    RV32_STATUS_WFI = 1,      /* Waiting for interrupt / UART input */
    RV32_STATUS_POWEROFF = 2, /* Guest requested poweroff via syscon */
    RV32_STATUS_REBOOT = 3,   /* Guest requested reboot via syscon */
    RV32_STATUS_FAULT = 4     /* Unrecoverable halt / double fault */
} rv32_status_t;

/* Privilege levels (currently M-mode is primary execution mode). */
enum {
    RV32_PRIV_U = 0,
    RV32_PRIV_S = 1,
    RV32_PRIV_M = 3
};

/* Optional host callback for immediate UART TX output. */
typedef void (*rv32_uart_tx_cb)(void *userdata, uint8_t ch);

typedef struct rv32_state {
    /* Architectural integer state */
    uint32_t regs[32];
    uint32_t pc;
    uint32_t priv;

    /* Machine CSRs */
    uint32_t mstatus;
    uint32_t mie;
    uint32_t mtvec;
    uint32_t mscratch;
    uint32_t mepc;
    uint32_t mcause;
    uint32_t mtval;
    uint32_t mip;
    uint32_t mcounteren;
    uint32_t medeleg;
    uint32_t mideleg;
    uint32_t satp;
    uint32_t stvec;
    uint32_t sscratch;
    uint32_t sepc;
    uint32_t scause;
    uint32_t stval;

    /* Counters & CLINT timer */
    uint64_t cycle;
    uint64_t instret;
    uint64_t mtime;
    uint64_t mtimecmp;
    bool timer_enabled;

    /* Atomic reservation for LR.W / SC.W */
    uint32_t reservation_addr;
    bool reservation_valid;

    /* Wait-for-interrupt flag */
    bool wfi;

    /* Backing RAM */
    uint8_t *ram;
    uint32_t ram_size;
    uint32_t ram_base;

    /* 8250/16550 UART registers and FIFOs */
    uint8_t uart_ier;
    uint8_t uart_lcr;
    uint8_t uart_mcr;
    uint8_t uart_scr;
    uint8_t uart_dll;
    uint8_t uart_dlm;
    uint8_t uart_fcr;

    uint8_t uart_rx_buf[RV32_UART_RX_CAP];
    uint32_t uart_rx_head;
    uint32_t uart_rx_tail;

    uint8_t uart_tx_buf[RV32_UART_TX_CAP];
    uint32_t uart_tx_head;
    uint32_t uart_tx_tail;

    rv32_uart_tx_cb uart_tx_cb;
    void *uart_tx_userdata;

    /* Exit / debug info */
    rv32_status_t status;
    uint32_t fault_pc;
    uint32_t fault_cause;
    uint32_t fault_tval;
} rv32_state_t;

/* Initialize emulator state over a caller-provided RAM buffer. */
void rv32_init(rv32_state_t *cpu, uint8_t *ram, uint32_t ram_size, uint32_t ram_base);

/* Reset CPU registers/CSRs/devices while preserving RAM contents. */
void rv32_reset(rv32_state_t *cpu, uint32_t start_pc, uint32_t dtb_addr);

/* Register an optional callback invoked whenever the guest writes a UART byte. */
void rv32_set_uart_tx_callback(rv32_state_t *cpu, rv32_uart_tx_cb cb, void *userdata);

/* Push a byte from the host keyboard into the guest UART RX FIFO. Returns false if full. */
bool rv32_uart_push_rx(rv32_state_t *cpu, uint8_t ch);

/* Pop pending UART TX bytes into out (up to max_len). Returns number of bytes popped. */
uint32_t rv32_uart_pop_tx(rv32_state_t *cpu, uint8_t *out, uint32_t max_len);

/* Number of unread bytes available in UART TX FIFO. */
uint32_t rv32_uart_tx_available(const rv32_state_t *cpu);

/* Advance CLINT mtime by elapsed_us microseconds (updates MTIP and wakes WFI if due). */
void rv32_advance_timer(rv32_state_t *cpu, uint64_t elapsed_ticks);

/* Execute up to max_instructions instructions. */
rv32_status_t rv32_run(rv32_state_t *cpu, uint32_t max_instructions);

/* Convenience helper to copy a guest image into RAM at physical address addr. */
bool rv32_load_bytes(rv32_state_t *cpu, uint32_t addr, const uint8_t *data, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* RV32EMU_H */
