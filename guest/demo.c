/*
 * Bare-metal RV32IMA demo shell running inside our custom C/Wasm emulator.
 * Shows real RISC-V machine code executing UART I/O, CSR reads, RV32M math,
 * CLINT timer reads, and Syscon poweroff/reboot.
 */

#include <stdint.h>

#define UART_BASE   0x10000000u
#define UART_RBR    (*(volatile uint8_t *)(UART_BASE + 0))
#define UART_THR    (*(volatile uint8_t *)(UART_BASE + 0))
#define UART_LSR    (*(volatile uint8_t *)(UART_BASE + 5))

#define CLINT_MTIME_LO (*(volatile uint32_t *)(0x1100BFF8u))
#define CLINT_MTIME_HI (*(volatile uint32_t *)(0x1100BFFCu))

#define SYSCON      (*(volatile uint32_t *)(0x11100000u))

static void putc_hw(char c) {
    if (c == '\n') {
        UART_THR = '\r';
    }
    UART_THR = (uint8_t)c;
}

static void puts_hw(const char *s) {
    while (*s) {
        putc_hw(*s++);
    }
}

static int has_rx(void) {
    return (UART_LSR & 0x01u) != 0;
}

static char getc_hw(void) {
    while (!has_rx()) {
        /* Hint host to yield while idle */
    }
    return (char)UART_RBR;
}

static void print_uint(uint32_t v) {
    char buf[16];
    int i = 0;
    if (v == 0) {
        putc_hw('0');
        return;
    }
    while (v > 0 && i < 15) {
        buf[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i > 0) {
        putc_hw(buf[--i]);
    }
}

static void print_hex(uint32_t v) {
    static const char hex[] = "0123456789abcdef";
    puts_hw("0x");
    for (int i = 28; i >= 0; i -= 4) {
        putc_hw(hex[(v >> i) & 0xFu]);
    }
}

static int streq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a++ != *b++) return 0;
    }
    return *a == *b;
}

static int starts_with(const char *s, const char *prefix) {
    while (*prefix) {
        if (*s++ != *prefix++) return 0;
    }
    return 1;
}

static uint32_t read_csr_misa(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, misa" : "=r"(v));
    return v;
}

static uint32_t read_csr_mcycle(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

static uint32_t read_csr_minstret(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, minstret" : "=r"(v));
    return v;
}

static uint32_t read_csr_mhartid(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, mhartid" : "=r"(v));
    return v;
}

static uint32_t parse_uint(const char *s) {
    uint32_t v = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

static void cmd_uname(void) {
    puts_hw("rv32emu-demo 0.1.0 riscv32 RV32IMA bare-metal (Wasm/C)\n");
}

static void cmd_info(void) {
    uint32_t misa = read_csr_misa();
    puts_hw("  ____  __     ______ ___  \n");
    puts_hw(" |  _ \\ \\ \\   / /___ \\__ \\ \n");
    puts_hw(" | |_) | \\ \\ / /  __) | ) |\n");
    puts_hw(" |  _ <   \\ V /  / __// __/ \n");
    puts_hw(" |_| \\_\\   \\_/  |_____|____|\n");
    puts_hw("\n");
    puts_hw("Arch    : RV32IMA (misa = ");
    print_hex(misa);
    puts_hw(")\n");
    puts_hw("Hart ID : ");
    print_uint(read_csr_mhartid());
    puts_hw("\n");
    puts_hw("Cycles  : ");
    print_uint(read_csr_mcycle());
    puts_hw("\n");
    puts_hw("Instret : ");
    print_uint(read_csr_minstret());
    puts_hw("\n");
    puts_hw("MTIME   : ");
    print_uint(CLINT_MTIME_LO);
    puts_hw(" us\n");
}

static void cmd_fib(const char *arg) {
    uint32_t n = parse_uint(arg);
    if (n == 0) n = 15;
    if (n > 46) n = 46;
    uint32_t a = 0, b = 1;
    puts_hw("fib(");
    print_uint(n);
    puts_hw("): ");
    for (uint32_t i = 0; i <= n; ++i) {
        print_uint(a);
        if (i < n) puts_hw(", ");
        uint32_t next = a + b;
        a = b;
        b = next;
    }
    puts_hw("\n");
}

static void cmd_bench(void) {
    uint32_t c0 = read_csr_mcycle();
    uint32_t acc = 123456789u;
    for (uint32_t i = 1; i <= 50000u; ++i) {
        acc = (acc * 1664525u + 1013904223u) ^ (i * 2654435761u);
    }
    uint32_t c1 = read_csr_mcycle();
    puts_hw("Ran 50000 RV32IM iterations. checksum=");
    print_hex(acc);
    puts_hw(" cycles=");
    print_uint(c1 - c0);
    puts_hw("\n");
}

static void cmd_help(void) {
    puts_hw("Available commands (running real RV32IMA code!):\n");
    puts_hw("  help        Show this help\n");
    puts_hw("  uname       Show system info\n");
    puts_hw("  info        Show ASCII logo, CSRs, cycles, and timer\n");
    puts_hw("  uptime      Show CLINT mtime in ms\n");
    puts_hw("  echo <msg>  Echo text back over 8250 UART\n");
    puts_hw("  fib <n>     Compute Fibonacci sequence (max 46)\n");
    puts_hw("  bench       Run a quick RV32IM loop benchmark\n");
    puts_hw("  clear       Clear terminal screen\n");
    puts_hw("  reboot      Trigger syscon reboot (0x7777)\n");
    puts_hw("  poweroff    Trigger syscon poweroff (0x5555)\n");
    puts_hw("\nTip: Load a real RV32IMA Linux Image + DTB from the toolbar above!\n");
}

int main(void) {
    char line[128];

    puts_hw("\x1b[32m[    0.000000]\x1b[0m rv32emu built-in bare-metal demo ROM\n");
    puts_hw("\x1b[32m[    0.001000]\x1b[0m CPU: RV32IMA + Zicsr, misa=");
    print_hex(read_csr_misa());
    puts_hw(", UART=0x10000000, CLINT=0x11000000\n");
    puts_hw("\x1b[32m[    0.002000]\x1b[0m Ready! Type 'help' for commands.\n\n");

    for (;;) {
        puts_hw("\x1b[1;36mriscv\x1b[0m:\x1b[1;34m/\x1b[0m# ");
        int len = 0;
        for (;;) {
            char c = getc_hw();
            if (c == '\r' || c == '\n') {
                putc_hw('\n');
                line[len] = '\0';
                break;
            } else if (c == 0x7F || c == '\b') {
                if (len > 0) {
                    len--;
                    puts_hw("\b \b");
                }
            } else if (c >= 0x20 && c < 0x7F && len < (int)sizeof(line) - 1) {
                line[len++] = c;
                putc_hw(c);
            }
        }

        if (len == 0) {
            continue;
        } else if (streq(line, "help")) {
            cmd_help();
        } else if (streq(line, "uname") || streq(line, "uname -a")) {
            cmd_uname();
        } else if (streq(line, "info") || streq(line, "neofetch")) {
            cmd_info();
        } else if (streq(line, "uptime")) {
            uint32_t ms = CLINT_MTIME_LO / 1000u;
            puts_hw("uptime: ");
            print_uint(ms);
            puts_hw(" ms (mtime_hi=");
            print_uint(CLINT_MTIME_HI);
            puts_hw(")\n");
        } else if (starts_with(line, "echo ")) {
            puts_hw(line + 5);
            putc_hw('\n');
        } else if (streq(line, "echo")) {
            putc_hw('\n');
        } else if (starts_with(line, "fib ")) {
            cmd_fib(line + 4);
        } else if (streq(line, "fib")) {
            cmd_fib("15");
        } else if (streq(line, "bench")) {
            cmd_bench();
        } else if (streq(line, "clear")) {
            puts_hw("\x1b[2J\x1b[H");
        } else if (streq(line, "reboot")) {
            puts_hw("Rebooting...\n");
            SYSCON = 0x7777u;
        } else if (streq(line, "poweroff") || streq(line, "halt")) {
            puts_hw("System halted.\n");
            SYSCON = 0x5555u;
        } else {
            puts_hw("sh: ");
            puts_hw(line);
            puts_hw(": command not found (try 'help')\n");
        }
    }
}
