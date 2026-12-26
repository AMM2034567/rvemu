#include "rv32emu.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Minimal instruction encoders for self-contained tests */
static uint32_t enc_r(uint32_t funct7, uint32_t rs2, uint32_t rs1, uint32_t funct3, uint32_t rd, uint32_t op) {
    return (funct7 << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | op;
}
static uint32_t enc_i(int32_t imm, uint32_t rs1, uint32_t funct3, uint32_t rd, uint32_t op) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | op;
}
static uint32_t enc_s(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t funct3, uint32_t op) {
    uint32_t u = (uint32_t)imm & 0xFFFu;
    return ((u >> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | ((u & 0x1Fu) << 7) | op;
}
static uint32_t enc_b(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t funct3) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 12) & 1u) << 31) | (((u >> 5) & 0x3Fu) << 25) | (rs2 << 20) |
           (rs1 << 15) | (funct3 << 12) | (((u >> 1) & 0xFu) << 8) | (((u >> 11) & 1u) << 7) | 0x63u;
}
static uint32_t enc_u(uint32_t imm20, uint32_t rd, uint32_t op) {
    return (imm20 & 0xFFFFF000u) | (rd << 7) | op;
}
static uint32_t enc_j(int32_t imm, uint32_t rd) {
    uint32_t u = (uint32_t)imm;
    return (((u >> 20) & 1u) << 31) | (((u >> 1) & 0x3FFu) << 21) |
           (((u >> 11) & 1u) << 20) | (((u >> 12) & 0xFFu) << 12) | (rd << 7) | 0x6Fu;
}
static uint32_t enc_amo(uint32_t funct5, uint32_t rs2, uint32_t rs1, uint32_t rd) {
    return enc_r(funct5 << 2, rs2, rs1, 2u, rd, 0x2Fu);
}
static uint32_t enc_csr(uint32_t csr, uint32_t rs1_or_uimm, uint32_t funct3, uint32_t rd) {
    return ((csr & 0xFFFu) << 20) | (rs1_or_uimm << 15) | (funct3 << 12) | (rd << 7) | 0x73u;
}

static uint32_t addi(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 0, rd, 0x13u); }
static uint32_t lui(uint32_t rd, uint32_t imm) { return enc_u(imm, rd, 0x37u); }
static uint32_t sw(uint32_t rs2, uint32_t rs1, int32_t imm) { return enc_s(imm, rs2, rs1, 2, 0x23u); }
static uint32_t lw(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 2, rd, 0x03u); }
static uint32_t lb(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 0, rd, 0x03u); }
static uint32_t lbu(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 4, rd, 0x03u); }
static uint32_t sb(uint32_t rs2, uint32_t rs1, int32_t imm) { return enc_s(imm, rs2, rs1, 0, 0x23u); }

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
        exit(1); \
    } \
} while (0)

static void emit_prog(rv32_state_t *cpu, const uint32_t *insns, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        uint8_t b[4] = {
            (uint8_t)(insns[i] & 0xFFu),
            (uint8_t)((insns[i] >> 8) & 0xFFu),
            (uint8_t)((insns[i] >> 16) & 0xFFu),
            (uint8_t)((insns[i] >> 24) & 0xFFu),
        };
        rv32_load_bytes(cpu, RV32_RAM_BASE + (uint32_t)(i * 4), b, 4);
    }
}

static void poweroff_seq(uint32_t *buf, size_t *idx) {
    buf[(*idx)++] = lui(28, RV32_SYSCON_BASE);
    buf[(*idx)++] = lui(29, 0x5000u);
    buf[(*idx)++] = addi(29, 29, 0x555); /* 0x5555 */
    buf[(*idx)++] = sw(29, 28, 0);
}

static void test_rv32i_alu_and_branch(uint8_t *ram, uint32_t ram_size) {
    rv32_state_t cpu;
    rv32_init(&cpu, ram, ram_size, RV32_RAM_BASE);

    uint32_t prog[32];
    size_t n = 0;
    prog[n++] = addi(1, 0, 42);                  /* x1 = 42 */
    prog[n++] = addi(2, 0, -10);                 /* x2 = -10 */
    prog[n++] = enc_r(0x00, 2, 1, 0, 3, 0x33u);  /* x3 = x1 + x2 = 32 */
    prog[n++] = enc_r(0x20, 2, 1, 0, 4, 0x33u);  /* x4 = x1 - x2 = 52 */
    prog[n++] = enc_r(0x00, 2, 1, 2, 5, 0x33u);  /* x5 = (42 < -10) signed = 0 */
    prog[n++] = enc_r(0x00, 2, 1, 3, 6, 0x33u);  /* x6 = (42 < 0xFFFFFFF6) unsigned = 1 */
    prog[n++] = addi(0, 1, 99);                  /* x0 stays 0 */
    prog[n++] = enc_b(8, 2, 1, 4);               /* blt x1, x2 -> not taken */
    prog[n++] = addi(7, 0, 123);                 /* x7 = 123 */
    prog[n++] = enc_j(8, 8);                     /* x8 = pc+4, skip next */
    prog[n++] = addi(7, 0, 999);                 /* skipped */
    prog[n++] = lui(9, RV32_RAM_BASE);
    prog[n++] = addi(9, 9, 0x200);
    prog[n++] = addi(10, 0, -1);                 /* 0xFFFFFFFF */
    prog[n++] = sb(10, 9, 0);
    prog[n++] = lb(11, 9, 0);                    /* x11 = -1 */
    prog[n++] = lbu(12, 9, 0);                   /* x12 = 255 */
    poweroff_seq(prog, &n);

    emit_prog(&cpu, prog, n);
    rv32_status_t st = rv32_run(&cpu, 100);
    CHECK(st == RV32_STATUS_POWEROFF, "RV32I should power off cleanly");
    CHECK(cpu.regs[0] == 0, "x0 must remain 0");
    CHECK(cpu.regs[3] == 32u, "ADD result");
    CHECK(cpu.regs[4] == 52u, "SUB result");
    CHECK(cpu.regs[5] == 0u, "SLT result");
    CHECK(cpu.regs[6] == 1u, "SLTU result");
    CHECK(cpu.regs[7] == 123u, "BRANCH/JAL skip");
    CHECK(cpu.regs[8] == RV32_RAM_BASE + 10 * 4, "JAL link address");
    CHECK(cpu.regs[11] == 0xFFFFFFFFu, "LB sign extension");
    CHECK(cpu.regs[12] == 255u, "LBU zero extension");
    printf("PASS: test_rv32i_alu_and_branch\n");
}

static void test_rv32m(uint8_t *ram, uint32_t ram_size) {
    rv32_state_t cpu;
    rv32_init(&cpu, ram, ram_size, RV32_RAM_BASE);

    uint32_t prog[32];
    size_t n = 0;
    prog[n++] = lui(1, 0x80000000u);             /* INT32_MIN */
    prog[n++] = addi(2, 0, -1);                  /* -1 */
    prog[n++] = addi(3, 0, 0);                   /* 0 */
    prog[n++] = addi(4, 0, 7);                   /* 7 */
    prog[n++] = enc_r(0x01, 4, 2, 0, 5, 0x33u);  /* MUL: -7 */
    prog[n++] = enc_r(0x01, 2, 1, 4, 6, 0x33u);  /* DIV overflow: INT32_MIN */
    prog[n++] = enc_r(0x01, 2, 1, 6, 7, 0x33u);  /* REM overflow: 0 */
    prog[n++] = enc_r(0x01, 3, 4, 4, 8, 0x33u);  /* DIV by 0: -1 */
    prog[n++] = enc_r(0x01, 3, 4, 6, 9, 0x33u);  /* REM by 0: 7 */
    prog[n++] = enc_r(0x01, 2, 2, 3, 10, 0x33u); /* MULHU(-1, -1) = 0xFFFFFFFE */
    poweroff_seq(prog, &n);

    emit_prog(&cpu, prog, n);
    rv32_status_t st = rv32_run(&cpu, 100);
    CHECK(st == RV32_STATUS_POWEROFF, "RV32M poweroff");
    CHECK(cpu.regs[5] == (uint32_t)-7, "MUL");
    CHECK(cpu.regs[6] == 0x80000000u, "DIV overflow");
    CHECK(cpu.regs[7] == 0u, "REM overflow");
    CHECK(cpu.regs[8] == 0xFFFFFFFFu, "DIV by zero");
    CHECK(cpu.regs[9] == 7u, "REM by zero");
    CHECK(cpu.regs[10] == 0xFFFFFFFEu, "MULHU");
    printf("PASS: test_rv32m\n");
}

static void test_rv32a(uint8_t *ram, uint32_t ram_size) {
    rv32_state_t cpu;
    rv32_init(&cpu, ram, ram_size, RV32_RAM_BASE);

    uint32_t prog[32];
    size_t n = 0;
    prog[n++] = lui(1, RV32_RAM_BASE);
    prog[n++] = addi(1, 1, 0x300);
    prog[n++] = addi(2, 0, 10);
    prog[n++] = sw(2, 1, 0);                     /* mem = 10 */
    prog[n++] = enc_amo(0x00, 2, 1, 3);          /* AMOADD: x3 = 10, mem = 20 */
    prog[n++] = enc_amo(0x02, 0, 1, 4);          /* LR.W: x4 = 20 */
    prog[n++] = addi(5, 0, 77);
    prog[n++] = enc_amo(0x03, 5, 1, 6);          /* SC.W: x6 = 0 (success), mem = 77 */
    prog[n++] = enc_amo(0x03, 2, 1, 7);          /* SC.W: x7 = 1 (fail, reservation cleared) */
    prog[n++] = lw(8, 1, 0);                     /* x8 = 77 */
    prog[n++] = enc_amo(0x02, 0, 1, 9);          /* LR.W: x9 = 77 */
    prog[n++] = sw(2, 1, 0);                     /* Intervening store invalidates reservation */
    prog[n++] = enc_amo(0x03, 5, 1, 10);         /* SC.W: x10 = 1 (fail) */
    poweroff_seq(prog, &n);

    emit_prog(&cpu, prog, n);
    rv32_status_t st = rv32_run(&cpu, 100);
    CHECK(st == RV32_STATUS_POWEROFF, "RV32A poweroff");
    CHECK(cpu.regs[3] == 10u, "AMOADD old value");
    CHECK(cpu.regs[4] == 20u, "LR.W after AMOADD");
    CHECK(cpu.regs[6] == 0u, "SC.W success");
    CHECK(cpu.regs[7] == 1u, "SC.W second fails");
    CHECK(cpu.regs[8] == 77u, "mem after SC.W");
    CHECK(cpu.regs[10] == 1u, "SC.W fails after store");
    printf("PASS: test_rv32a\n");
}

static void test_csr_trap_timer_and_uart(uint8_t *ram, uint32_t ram_size) {
    rv32_state_t cpu;
    rv32_init(&cpu, ram, ram_size, RV32_RAM_BASE);

    /* Trap handler at 0x80000100:
     * - saves mcause to x20, mepc to x21
     * - if IRQ (mcause < 0 signed): disables MTIE in mie and returns to mepc
     * - else (exception): advances mepc by 4 and returns
     */
    uint32_t handler[] = {
        enc_csr(0x342u, 0, 2, 20), /* 0: csrrs x20, mcause, x0 */
        enc_csr(0x341u, 0, 2, 21), /* 1: csrrs x21, mepc, x0 */
        enc_b(16, 0, 20, 4),       /* 2: blt x20, x0, irq_path (+16 -> idx 6) */
        addi(22, 21, 4),           /* 3: addi x22, x21, 4 */
        enc_csr(0x341u, 22, 1, 0), /* 4: csrrw x0, mepc, x22 */
        0x30200073u,               /* 5: mret */
        addi(22, 0, 0x80),         /* 6: irq_path: li x22, 0x80 */
        enc_csr(0x304u, 22, 3, 0), /* 7: csrrc x0, mie, x22 (disable MTIE) */
        0x30200073u                /* 8: mret */
    };
    for (size_t i = 0; i < sizeof(handler) / sizeof(handler[0]); ++i) {
        uint8_t b[4] = {
            (uint8_t)(handler[i] & 0xFFu),
            (uint8_t)((handler[i] >> 8) & 0xFFu),
            (uint8_t)((handler[i] >> 16) & 0xFFu),
            (uint8_t)((handler[i] >> 24) & 0xFFu),
        };
        rv32_load_bytes(&cpu, RV32_RAM_BASE + 0x100u + (uint32_t)(i * 4), b, 4);
    }

    uint32_t prog[32];
    size_t n = 0;
    prog[n++] = lui(1, RV32_RAM_BASE);
    prog[n++] = addi(1, 1, 0x100);
    prog[n++] = enc_csr(0x305u, 1, 1, 0);        /* csrw mtvec, handler */
    prog[n++] = 0x00000073u;                     /* ecall -> trap, mcause=11 */
    prog[n++] = lui(2, RV32_UART_BASE);
    prog[n++] = addi(3, 0, 'O');
    prog[n++] = sb(3, 2, 0);
    prog[n++] = addi(3, 0, 'K');
    prog[n++] = sb(3, 2, 0);
    prog[n++] = lb(4, 2, 0);                     /* read RX 'X' */
    /* Enable timer IRQ in mie & mstatus and wait in WFI */
    prog[n++] = addi(5, 0, 0x80);                /* MTIE = bit 7 */
    prog[n++] = enc_csr(0x304u, 5, 1, 0);        /* csrw mie, x5 */
    prog[n++] = addi(6, 0, 0x08);                /* MIE = bit 3 */
    prog[n++] = enc_csr(0x300u, 6, 2, 0);        /* csrs mstatus, x6 */
    prog[n++] = lui(7, RV32_CLINT_BASE);
    prog[n++] = addi(8, 0, 50);
    prog[n++] = sw(8, 7, 0x4000 - 0);            /* wait: 0x4000 too big for imm12, do lui+add */
    /* Replace above 3 insns properly below */
    n -= 3;
    prog[n++] = lui(7, RV32_CLINT_BASE + 0x4000u);
    prog[n++] = addi(8, 0, 50);
    prog[n++] = sw(8, 7, 0);                     /* mtimecmp_lo = 50 */
    prog[n++] = sw(0, 7, 4);                     /* mtimecmp_hi = 0 */
    prog[n++] = 0x10500073u;                     /* wfi */
    poweroff_seq(prog, &n);

    emit_prog(&cpu, prog, n);
    CHECK(rv32_uart_push_rx(&cpu, 'X'), "push UART RX");

    rv32_status_t st = rv32_run(&cpu, 100);
    CHECK(st == RV32_STATUS_WFI, "should enter WFI");
    CHECK(cpu.regs[20] == 11u, "ECALL mcause = 11");
    CHECK(cpu.regs[4] == 'X', "UART RX byte read");

    uint8_t tx[16];
    uint32_t tx_len = rv32_uart_pop_tx(&cpu, tx, sizeof(tx));
    CHECK(tx_len == 2 && tx[0] == 'O' && tx[1] == 'K', "UART TX output");

    /* Now advance timer past mtimecmp -> wakes WFI & fires MTI -> returns & powers off */
    rv32_advance_timer(&cpu, 60);
    st = rv32_run(&cpu, 100);
    CHECK(st == RV32_STATUS_POWEROFF, "should return from timer IRQ and power off");
    CHECK(cpu.regs[20] == (0x80000000u | 7u), "timer IRQ mcause");
    printf("PASS: test_csr_trap_timer_and_uart\n");
}

int main(void) {
    uint32_t ram_size = 1024u * 1024u;
    uint8_t *ram = (uint8_t *)calloc(1, ram_size);
    CHECK(ram != NULL, "alloc RAM");

    test_rv32i_alu_and_branch(ram, ram_size);
    test_rv32m(ram, ram_size);
    test_rv32a(ram, ram_size);
    test_csr_trap_timer_and_uart(ram, ram_size);

    free(ram);
    printf("ALL TESTS PASSED!\n");
    return 0;
}
