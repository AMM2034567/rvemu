#include "rv64.h"

static inline bool uart_rx_empty(const rv64_uart_t *u) {
    return u->rx_head == u->rx_tail;
}

void rv64_uart_reset(rv64_state_t *cpu) {
    rv64_uart_tx_cb cb = cpu->uart.tx_cb;
    void *ud = cpu->uart.tx_userdata;
    rv64_memzero(&cpu->uart, sizeof(cpu->uart));
    cpu->uart.tx_cb = cb;
    cpu->uart.tx_userdata = ud;
    cpu->uart.thre_irq_pending = true;
}

void rv64_uart_update_irq(rv64_state_t *cpu) {
    rv64_uart_t *u = &cpu->uart;
    bool rx_irq = (u->ier & 0x01u) && !uart_rx_empty(u);
    bool tx_irq = (u->ier & 0x02u) && u->thre_irq_pending;
    rv64_plic_set_irq(cpu, RV64_IRQ_UART, rx_irq || tx_irq);
}

uint32_t rv64_uart_read(rv64_state_t *cpu, uint32_t offset) {
    rv64_uart_t *u = &cpu->uart;
    bool dlab = (u->lcr & 0x80u) != 0;

    switch (offset) {
    case 0:
        if (dlab) return u->dll;
        if (uart_rx_empty(u)) return 0;
        {
            uint8_t ch = u->rx_buf[u->rx_tail];
            u->rx_tail = (u->rx_tail + 1u) & (RV64_UART_RX_CAP - 1u);
            rv64_uart_update_irq(cpu);
            return ch;
        }
    case 1:
        return dlab ? u->dlm : u->ier;
    case 2: /* IIR */
        if ((u->ier & 0x01u) && !uart_rx_empty(u)) {
            return 0xC4u; /* RX Data Available (with FIFO enabled indication) */
        }
        if ((u->ier & 0x02u) && u->thre_irq_pending) {
            u->thre_irq_pending = false;
            rv64_uart_update_irq(cpu);
            return 0xC2u; /* THR Empty */
        }
        return 0xC1u; /* No interrupt pending */
    case 3:
        return u->lcr;
    case 4:
        return u->mcr;
    case 5: /* LSR */
        return 0x60u | (uart_rx_empty(u) ? 0x00u : 0x01u);
    case 6: /* MSR: DCD | DSR | CTS asserted */
        return 0xB0u;
    case 7:
        return u->scr;
    default:
        return 0x00u;
    }
}

void rv64_uart_write(rv64_state_t *cpu, uint32_t offset, uint8_t val) {
    rv64_uart_t *u = &cpu->uart;
    bool dlab = (u->lcr & 0x80u) != 0;

    switch (offset) {
    case 0:
        if (dlab) {
            u->dll = val;
        } else if (u->mcr & 0x10u) {
            /* MCR loopback mode: loop TX byte straight back into RX FIFO */
            uint32_t next = (u->rx_head + 1u) & (RV64_UART_RX_CAP - 1u);
            if (next != u->rx_tail) {
                u->rx_buf[u->rx_head] = val;
                u->rx_head = next;
            }
            rv64_uart_update_irq(cpu);
        } else {
            if (u->tx_cb) {
                u->tx_cb(u->tx_userdata, val);
            }
            uint32_t next = (u->tx_head + 1u) & (RV64_UART_TX_CAP - 1u);
            if (next != u->tx_tail) {
                u->tx_buf[u->tx_head] = val;
                u->tx_head = next;
            }
            u->thre_irq_pending = true;
            rv64_uart_update_irq(cpu);
        }
        break;
    case 1:
        if (dlab) {
            u->dlm = val;
        } else {
            bool was_tx_en = (u->ier & 0x02u) != 0;
            u->ier = val;
            if (!was_tx_en && (val & 0x02u)) {
                u->thre_irq_pending = true;
            }
            rv64_uart_update_irq(cpu);
        }
        break;
    case 2:
        u->fcr = val;
        if (val & 0x02u) {
            u->rx_head = 0;
            u->rx_tail = 0;
        }
        rv64_uart_update_irq(cpu);
        break;
    case 3:
        u->lcr = val;
        break;
    case 4:
        u->mcr = val;
        break;
    case 7:
        u->scr = val;
        break;
    default:
        break;
    }
}
