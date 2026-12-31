#include "rv64.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
        exit(1); \
    } \
} while (0)

/* Minimal RV64 encoders */
static uint32_t enc_r(uint32_t f7, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static uint32_t enc_i(int32_t imm, uint32_t rs1, uint32_t f3, uint32_t rd, uint32_t op) {
    return (((uint32_t)imm & 0xFFFu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op;
}
static uint32_t enc_s(int32_t imm, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t op) {
    uint32_t u = (uint32_t)imm & 0xFFFu;
    return ((u >> 5) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((u & 0x1Fu) << 7) | op;
}
static uint32_t enc_u(uint32_t imm, uint32_t rd, uint32_t op) { return (imm & 0xFFFFF000u) | (rd << 7) | op; }
static uint32_t enc_amo(uint32_t f5, uint32_t rs2, uint32_t rs1, uint32_t f3, uint32_t rd) {
    return enc_r(f5 << 2, rs2, rs1, f3, rd, 0x2Fu);
}
static uint32_t addi(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 0, rd, 0x13u); }
static uint32_t addiw(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 0, rd, 0x1Bu); }
static uint32_t lui(uint32_t rd, uint32_t imm) { return enc_u(imm, rd, 0x37u); }
static uint32_t slli(uint32_t rd, uint32_t rs1, uint32_t shamt) { return enc_i((int32_t)shamt, rs1, 1, rd, 0x13u); }
static uint32_t sd(uint32_t rs2, uint32_t rs1, int32_t imm) { return enc_s(imm, rs2, rs1, 3, 0x23u); }
static uint32_t ld(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 3, rd, 0x03u); }
static uint32_t lw(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 2, rd, 0x03u); }
static uint32_t lwu(uint32_t rd, uint32_t rs1, int32_t imm) { return enc_i(imm, rs1, 6, rd, 0x03u); }
static uint32_t sw(uint32_t rs2, uint32_t rs1, int32_t imm) { return enc_s(imm, rs2, rs1, 2, 0x23u); }

static void emit32(rv64_state_t *cpu, uint64_t addr, const uint32_t *insns, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        rv64_phys_write(cpu, addr + i * 4, 4, insns[i]);
    }
}

static void poweroff_seq(uint32_t *buf, size_t *n) {
    buf[(*n)++] = lui(28, (uint32_t)RV64_SYSCON_BASE);
    buf[(*n)++] = lui(29, 0x5000u);
    buf[(*n)++] = addi(29, 29, 0x555);
    buf[(*n)++] = sw(29, 28, 0);
}

static void test_rv64i_m_a(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, false);

    uint32_t p[64];
    size_t n = 0;
    /* 64-bit shift & *W sign extension */
    p[n++] = addi(1, 0, -1);                     /* x1 = 0xFFFFFFFFFFFFFFFF */
    p[n++] = enc_i(63, 1, 1, 2, 0x13u);          /* slli x2, x1, 63 = 0x8000000000000000 */
    p[n++] = enc_i(63, 2, 5, 3, 0x13u);          /* srli x3, x2, 63 = 1 */
    p[n++] = lui(4, 0x7FFFF000u);
    p[n++] = addiw(4, 4, 0x7FF);
    p[n++] = addiw(4, 4, 0x7FF);
    p[n++] = addiw(5, 4, 0x7FF);                 /* overflows int32 -> negative sign-extended */
    /* Build 0x0000000080000000 in x6 (avoid LUI sign-extension on RV64!) */
    p[n++] = addi(6, 0, 1);
    p[n++] = slli(6, 6, 31);
    p[n++] = addi(6, 6, 0x400);
    p[n++] = sd(1, 6, 0);
    p[n++] = lw(7, 6, 0);                        /* 0xFFFFFFFFFFFFFFFF */
    p[n++] = lwu(8, 6, 0);                       /* 0x00000000FFFFFFFF */
    /* RV64M: MULHU(-1,-1), DIVW overflow, REMW overflow */
    p[n++] = enc_r(1, 1, 1, 3, 9, 0x33u);        /* mulhu x9 = 0xFFFFFFFFFFFFFFFE */
    p[n++] = lui(10, 0x80000000u);
    p[n++] = enc_r(1, 1, 10, 4, 11, 0x3Bu);      /* divw x11 = 0xFFFFFFFF80000000 */
    p[n++] = enc_r(1, 1, 10, 6, 12, 0x3Bu);      /* remw x12 = 0 */
    /* RV64A: LR.D / SC.D / AMOADD.D */
    p[n++] = addi(13, 0, 100);
    p[n++] = sd(13, 6, 16);
    p[n++] = addi(14, 6, 16);
    p[n++] = enc_amo(0x00, 13, 14, 3, 15);       /* amoadd.d x15=100, mem=200 */
    p[n++] = enc_amo(0x02, 0, 14, 3, 16);        /* lr.d x16=200 */
    p[n++] = enc_amo(0x03, 13, 14, 3, 17);       /* sc.d x17=0 (ok), mem=100 */
    p[n++] = ld(18, 14, 0);                      /* x18=100 */
    p[n++] = enc_amo(0x03, 13, 14, 3, 19);       /* sc.d x19=1 (fail) */
    poweroff_seq(p, &n);

    emit32(&cpu, RV64_RAM_BASE, p, n);
    CHECK(rv64_run(&cpu, 200) == RV64_STATUS_POWEROFF, "RV64I/M/A poweroff");
    CHECK(cpu.regs[2] == 0x8000000000000000ull, "SLLI 63");
    CHECK(cpu.regs[3] == 1ull, "SRLI 63");
    CHECK(cpu.regs[5] == 0xFFFFFFFF80000000ull || (int64_t)cpu.regs[5] < 0, "ADDIW sign-extend");
    CHECK(cpu.regs[7] == 0xFFFFFFFFFFFFFFFFull, "LW sign-extend");
    CHECK(cpu.regs[8] == 0x00000000FFFFFFFFull, "LWU zero-extend");
    CHECK(cpu.regs[9] == 0xFFFFFFFFFFFFFFFEull, "MULHU64");
    CHECK(cpu.regs[11] == 0xFFFFFFFF80000000ull, "DIVW overflow");
    CHECK(cpu.regs[12] == 0ull, "REMW overflow");
    CHECK(cpu.regs[15] == 100ull && cpu.regs[16] == 200ull, "AMOADD.D / LR.D");
    CHECK(cpu.regs[17] == 0ull && cpu.regs[18] == 100ull && cpu.regs[19] == 1ull, "SC.D");
    printf("PASS: test_rv64i_m_a\n");
}

static void test_rv64c(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, false);

    /* Pack 16-bit RV64C instructions followed by a 32-bit poweroff at 2-byte aligned PC! */
    uint16_t cprog[] = {
        0x4529u, /* c.li a0(x10), 10  (010 0 01010 01010 01) */
        0x0515u, /* c.addi a0, 5      -> a0 = 15 (000 0 01010 00101 01) */
        0x85AAu, /* c.mv a1(x11), a0  -> a1 = 15 (100 0 01011 01010 10) */
        0x95AEu, /* c.add a1, a1      -> a1 = 30 (100 1 01011 01011 10) */
        0x0581u, /* c.nop / c.addi a1, 0 */
    };
    for (size_t i = 0; i < sizeof(cprog) / sizeof(cprog[0]); ++i) {
        rv64_phys_write(&cpu, RV64_RAM_BASE + i * 2, 2, cprog[i]);
    }
    uint64_t tail = RV64_RAM_BASE + sizeof(cprog); /* 2-byte aligned (+10 bytes!) */
    uint32_t p[4]; size_t n = 0; poweroff_seq(p, &n);
    emit32(&cpu, tail, p, n);

    CHECK(rv64_run(&cpu, 100) == RV64_STATUS_POWEROFF, "RV64C poweroff");
    CHECK(cpu.regs[10] == 15ull, "C.LI + C.ADDI");
    CHECK(cpu.regs[11] == 30ull, "C.MV + C.ADD");
    printf("PASS: test_rv64c\n");
}

static void test_sv39_mmu(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true); /* S-mode */

    /* Build a tiny Sv39 page table:
     * root PT at 0x80010000:
     *   VPN[2]=2 (0x80000000..0xBFFFFFFF) -> 1 GiB identity leaf R|W|X|A|D
     *   VPN[2]=0x100 (0x40_0000_0000) -> L1 PT at 0x80011000
     * L1 PT at 0x80011000:
     *   VPN[1]=0 -> L0 PT at 0x80012000
     * L0 PT at 0x80012000:
     *   VPN[0]=0 -> PA 0x80020000 (R|W|A|D)
     *   VPN[0]=1 -> PA 0x80021000 (R|A, read-only)
     *   VPN[0]=2 -> PA 0x80022000 (R|W|U|A|D, user page)
     */
    uint64_t root_pa = 0x80010000ull;
    uint64_t l1_pa   = 0x80011000ull;
    uint64_t l0_pa   = 0x80012000ull;
    uint64_t p0_pa   = 0x80020000ull;
    uint64_t p1_pa   = 0x80021000ull;
    uint64_t p2_pa   = 0x80022000ull;

    /* 1 GiB identity superpage for RAM 0x80000000 */
    rv64_phys_write(&cpu, root_pa + 2 * 8, 8, ((0x80000000ull >> 12) << 10) | 0xCFu);
    rv64_phys_write(&cpu, root_pa + 0x100 * 8, 8, ((l1_pa >> 12) << 10) | 0x01u);
    rv64_phys_write(&cpu, l1_pa + 0 * 8, 8, ((l0_pa >> 12) << 10) | 0x01u);
    rv64_phys_write(&cpu, l0_pa + 0 * 8, 8, ((p0_pa >> 12) << 10) | 0xC7u); /* R|W|V|A|D */
    rv64_phys_write(&cpu, l0_pa + 1 * 8, 8, ((p1_pa >> 12) << 10) | 0x43u); /* R|V|A (RO) */
    rv64_phys_write(&cpu, l0_pa + 2 * 8, 8, ((p2_pa >> 12) << 10) | 0xD7u); /* R|W|U|V|A|D */

    cpu.satp = (8ull << 60) | (root_pa >> 12);
    rv64_tlb_flush_all(&cpu);

    /* Verify CSR_SATP WARL: unsupported modes (Sv48=9, Sv57=10) are ignored */
    {
        uint64_t expected_satp = cpu.satp;
        uint32_t satp_probe[] = {
            0x18051073u, /* csrw satp, a0 (Sv57=10) */
            0x180025f3u, /* csrr a1, satp */
            0x18061073u, /* csrw satp, a2 (Sv48=9) */
            0x180026f3u, /* csrr a3, satp */
            0x00100073u, /* ebreak */
        };
        rv64_load_bytes(&cpu, 0x80030000ull, (const uint8_t *)satp_probe, sizeof(satp_probe));
        cpu.pc = 0x80030000ull;
        cpu.regs[10] = (10ull << 60) | (root_pa >> 12);
        cpu.regs[12] = (9ull << 60) | (root_pa >> 12);
        cpu.regs[11] = 0;
        cpu.regs[13] = 0;
        cpu.medeleg = 0;
        rv64_run(&cpu, 4);
        CHECK(cpu.satp == expected_satp && cpu.regs[11] == expected_satp && cpu.regs[13] == expected_satp,
              "CSR_SATP ignores unsupported Sv48/Sv57 modes (WARL)");
        cpu.status = RV64_STATUS_OK;
        cpu.pc = RV64_RAM_BASE;
    }

    uint64_t va_rw = 0xFFFFFFC000000000ull;
    uint64_t va_ro = 0xFFFFFFC000001000ull;
    uint64_t va_u  = 0xFFFFFFC000002000ull;
    uint64_t cause = 0, val = 0;

    CHECK(rv64_vwrite(&cpu, va_rw, 8, 0x1122334455667788ull, &cause), "Sv39 4K write");
    CHECK(rv64_vread(&cpu, va_rw, 8, &val, &cause) && val == 0x1122334455667788ull, "Sv39 TLB hit read");
    CHECK(rv64_phys_read(&cpu, p0_pa, 8, &val) && val == 0x1122334455667788ull, "PA backing check");

    /* Write to RO page must fault with STORE_PAGE_FAULT (15) */
    CHECK(!rv64_vwrite(&cpu, va_ro, 4, 1, &cause) && cause == RV64_CAUSE_STORE_PAGE_FAULT, "RO page fault");

    /* S-mode cannot access U-page when SUM=0, succeeds when SUM=1 */
    CHECK(!rv64_vread(&cpu, va_u, 4, &val, &cause) && cause == RV64_CAUSE_LOAD_PAGE_FAULT, "SUM=0 blocks U page");
    cpu.mstatus |= RV64_MSTATUS_SUM;
    rv64_tlb_flush_all(&cpu);
    CHECK(rv64_vwrite(&cpu, va_u, 4, 0xCAFEBABEu, &cause), "SUM=1 allows U page");

    /* Non-canonical address must fault */
    CHECK(!rv64_vread(&cpu, 0x0080000000000000ull, 4, &val, &cause) &&
          cause == RV64_CAUSE_LOAD_PAGE_FAULT, "non-canonical VA fault");

    /* Identity 1 GiB superpage works */
    CHECK(rv64_vwrite(&cpu, 0x80030000ull, 8, 0xDEADBEEFCAFEBABEull, &cause), "1GiB superpage write");
    CHECK(rv64_phys_read(&cpu, 0x80030000ull, 8, &val) && val == 0xDEADBEEFCAFEBABEull, "1GiB superpage verify");
    printf("PASS: test_sv39_mmu\n");
}

/* In-memory fake disk for virtio-blk test */
static uint8_t g_disk[8 * 512];
static bool mem_blk_read(void *ud, uint64_t sec, uint8_t *buf, uint32_t cnt) {
    (void)ud; memcpy(buf, g_disk + sec * 512, cnt * 512); return true;
}
static bool mem_blk_write(void *ud, uint64_t sec, const uint8_t *buf, uint32_t cnt) {
    (void)ud; memcpy(g_disk + sec * 512, buf, cnt * 512); return true;
}

static void test_virtio_blk_and_plic(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    memset(g_disk, 0, sizeof(g_disk));
    memcpy(g_disk + 2 * 512, "HELLO-RV64-VIRTIO", sizeof("HELLO-RV64-VIRTIO"));

    rv64_blk_backend_t be = {
        .capacity_sectors = 8, .read_only = false, .userdata = NULL,
        .read = mem_blk_read, .write = mem_blk_write, .flush = NULL,
    };
    rv64_attach_blk(&cpu, &be);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    /* Configure PLIC S-mode context for IRQ 1 */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 1 * 4, 4, 1);         /* priority[1] = 1 */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x002080, 4, 1u << 1);/* enable IRQ 1 for S-ctx */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201000, 4, 0);      /* threshold = 0 */

    /* Check virtio-mmio v2 probe */
    uint64_t v = 0;
    CHECK(rv64_phys_read(&cpu, RV64_VIRTIO_BLK_BASE + 0x000, 4, &v) && v == 0x74726976u, "virtio magic");
    CHECK(rv64_phys_read(&cpu, RV64_VIRTIO_BLK_BASE + 0x004, 4, &v) && v == 2u, "virtio v2");
    CHECK(rv64_phys_read(&cpu, RV64_VIRTIO_BLK_BASE + 0x008, 4, &v) && v == 2u, "virtio blk dev id");
    CHECK(rv64_phys_read(&cpu, RV64_VIRTIO_BLK_BASE + 0x100, 4, &v) && v == 8u, "virtio capacity");

    /* Set up virtqueue 0 in guest RAM */
    uint64_t desc_pa   = 0x80040000ull;
    uint64_t avail_pa  = 0x80041000ull;
    uint64_t used_pa   = 0x80042000ull;
    uint64_t hdr_pa    = 0x80043000ull;
    uint64_t data_pa   = 0x80044000ull;
    uint64_t status_pa = 0x80045000ull;

    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x030, 4, 0);
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x038, 4, 16);
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x080, 4, (uint32_t)desc_pa);
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x090, 4, (uint32_t)avail_pa);
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x0A0, 4, (uint32_t)used_pa);
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x044, 4, 1); /* queue ready */

    /* Prepare VIRTIO_BLK_T_IN request for sector 2 */
    rv64_phys_write(&cpu, hdr_pa + 0, 4, 0);   /* type = IN */
    rv64_phys_write(&cpu, hdr_pa + 8, 8, 2);   /* sector = 2 */

    /* Desc 0: header */
    rv64_phys_write(&cpu, desc_pa + 0, 8, hdr_pa);
    rv64_phys_write(&cpu, desc_pa + 8, 4, 16);
    rv64_phys_write(&cpu, desc_pa + 12, 2, 1); /* NEXT */
    rv64_phys_write(&cpu, desc_pa + 14, 2, 1);
    /* Desc 1: 512-byte data buffer */
    rv64_phys_write(&cpu, desc_pa + 16, 8, data_pa);
    rv64_phys_write(&cpu, desc_pa + 24, 4, 512);
    rv64_phys_write(&cpu, desc_pa + 28, 2, 3); /* NEXT | WRITE */
    rv64_phys_write(&cpu, desc_pa + 30, 2, 2);
    /* Desc 2: 1-byte status */
    rv64_phys_write(&cpu, desc_pa + 32, 8, status_pa);
    rv64_phys_write(&cpu, desc_pa + 40, 4, 1);
    rv64_phys_write(&cpu, desc_pa + 44, 2, 2); /* WRITE */

    /* Avail ring: idx=1, ring[0]=0 */
    rv64_phys_write(&cpu, avail_pa + 4, 2, 0);
    rv64_phys_write(&cpu, avail_pa + 2, 2, 1);

    /* Notify queue 0 */
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x050, 4, 0);

    CHECK(strcmp((char *)rv64_ram_ptr(&cpu, data_pa, 32), "HELLO-RV64-VIRTIO") == 0, "virtio read data");
    CHECK(rv64_phys_read(&cpu, status_pa, 1, &v) && v == 0, "virtio status OK");
    CHECK(rv64_phys_read(&cpu, used_pa + 2, 2, &v) && v == 1, "used ring idx=1");
    CHECK((cpu.mip & RV64_MIP_SEIP) != 0, "PLIC raised SEIP");
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == 1u, "PLIC claim IRQ 1");
    rv64_phys_write(&cpu, RV64_VIRTIO_BLK_BASE + 0x064, 4, 1); /* IRQ ACK */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 1);    /* PLIC complete */
    CHECK((cpu.mip & RV64_MIP_SEIP) == 0, "SEIP cleared after ACK+complete");
    printf("PASS: test_virtio_blk_and_plic\n");
}

static uint8_t g_disk2[16 * 512];
static bool mem_blk2_read(void *ud, uint64_t sec, uint8_t *buf, uint32_t cnt) {
    (void)ud; memcpy(buf, g_disk2 + sec * 512, cnt * 512); return true;
}
static bool mem_blk2_write(void *ud, uint64_t sec, const uint8_t *buf, uint32_t cnt) {
    (void)ud; memcpy(g_disk2 + sec * 512, buf, cnt * 512); return true;
}

static void setup_blk_queue(rv64_state_t *cpu, uint64_t base, uint64_t desc_pa, uint64_t avail_pa, uint64_t used_pa) {
    rv64_phys_write(cpu, base + 0x030, 4, 0);
    rv64_phys_write(cpu, base + 0x038, 4, 16);
    rv64_phys_write(cpu, base + 0x080, 4, (uint32_t)desc_pa);
    rv64_phys_write(cpu, base + 0x090, 4, (uint32_t)avail_pa);
    rv64_phys_write(cpu, base + 0x0A0, 4, (uint32_t)used_pa);
    rv64_phys_write(cpu, base + 0x044, 4, 1);
}

static void submit_blk_req(rv64_state_t *cpu, uint64_t base, uint64_t desc_pa, uint64_t avail_pa,
                           uint64_t hdr_pa, uint64_t data_pa, uint64_t status_pa,
                           uint32_t type, uint64_t sector, uint32_t data_len, uint16_t data_flags,
                           uint16_t avail_idx) {
    rv64_phys_write(cpu, hdr_pa + 0, 4, type);
    rv64_phys_write(cpu, hdr_pa + 8, 8, sector);
    rv64_phys_write(cpu, desc_pa + 0, 8, hdr_pa);
    rv64_phys_write(cpu, desc_pa + 8, 4, 16);
    rv64_phys_write(cpu, desc_pa + 12, 2, 1);
    rv64_phys_write(cpu, desc_pa + 14, 2, 1);
    rv64_phys_write(cpu, desc_pa + 16, 8, data_pa);
    rv64_phys_write(cpu, desc_pa + 24, 4, data_len);
    rv64_phys_write(cpu, desc_pa + 28, 2, (uint16_t)(1u | data_flags));
    rv64_phys_write(cpu, desc_pa + 30, 2, 2);
    rv64_phys_write(cpu, desc_pa + 32, 8, status_pa);
    rv64_phys_write(cpu, desc_pa + 40, 4, 1);
    rv64_phys_write(cpu, desc_pa + 44, 2, 2);
    rv64_phys_write(cpu, avail_pa + 4 + (uint64_t)(avail_idx % 16) * 2ull, 2, 0);
    rv64_phys_write(cpu, avail_pa + 2, 2, (uint16_t)(avail_idx + 1u));
    rv64_phys_write(cpu, base + 0x050, 4, 0);
}

static void test_dual_virtio_blk_and_plic(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    memset(g_disk, 0, sizeof(g_disk));
    memset(g_disk2, 0, sizeof(g_disk2));
    memcpy(g_disk + 0, "RO-ISO-SLOT0", sizeof("RO-ISO-SLOT0"));

    rv64_blk_backend_t be0 = {
        .capacity_sectors = 8, .read_only = true, .userdata = NULL,
        .read = mem_blk_read, .write = mem_blk_write, .flush = NULL,
    };
    rv64_blk_backend_t be1 = {
        .capacity_sectors = 16, .read_only = false, .userdata = NULL,
        .read = mem_blk2_read, .write = mem_blk2_write, .flush = NULL,
    };
    rv64_attach_blk_slot(&cpu, 0, &be0);
    rv64_attach_blk_slot(&cpu, 1, &be1);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    const uint64_t blk0 = RV64_VIRTIO_BLK_BASE;
    const uint64_t blk1 = RV64_VIRTIO_BLK_BASE + RV64_VIRTIO_BLK_SIZE;

    /* Enable PLIC IRQs 1 and 2 for S-mode */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 1 * 4, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 2 * 4, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x002080, 4, (1u << 1) | (1u << 2));
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201000, 4, 0);

    uint64_t v = 0;
    CHECK(rv64_phys_read(&cpu, blk0 + 0x010, 4, &v) && (v & (1u << 5)) != 0, "slot0 reports RO");
    CHECK(rv64_phys_read(&cpu, blk1 + 0x010, 4, &v) && (v & (1u << 5)) == 0, "slot1 reports RW");
    CHECK(rv64_phys_read(&cpu, blk1 + 0x100, 4, &v) && v == 16u, "slot1 capacity=16");

    setup_blk_queue(&cpu, blk0, 0x80040000ull, 0x80041000ull, 0x80042000ull);
    setup_blk_queue(&cpu, blk1, 0x80050000ull, 0x80051000ull, 0x80052000ull);

    /* Check GET_ID returns distinct serials */
    submit_blk_req(&cpu, blk0, 0x80040000ull, 0x80041000ull, 0x80043000ull, 0x80044000ull, 0x80045000ull, 8, 0, 20, 2, 0);
    CHECK(strncmp((char *)rv64_ram_ptr(&cpu, 0x80044000ull, 12), "rv64emu-blk0", 12) == 0, "slot0 serial");
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == 1u, "slot0 raised IRQ 1");
    rv64_phys_write(&cpu, blk0 + 0x064, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 1);

    /* Slot 0 rejects writes (RO) */
    memcpy(rv64_ram_ptr(&cpu, 0x80044000ull, 16), "BLOCKED", sizeof("BLOCKED"));
    submit_blk_req(&cpu, blk0, 0x80040000ull, 0x80041000ull, 0x80043000ull, 0x80044000ull, 0x80045000ull, 1, 0, 512, 0, 1);
    CHECK(rv64_phys_read(&cpu, 0x80045000ull, 1, &v) && v == 1u, "slot0 write returns IOERR");
    rv64_phys_write(&cpu, blk0 + 0x064, 4, 1);
    rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 1);

    /* Slot 1 GET_ID + RW roundtrip + IRQ 2 */
    submit_blk_req(&cpu, blk1, 0x80050000ull, 0x80051000ull, 0x80053000ull, 0x80054000ull, 0x80055000ull, 8, 0, 20, 2, 0);
    CHECK(strncmp((char *)rv64_ram_ptr(&cpu, 0x80054000ull, 12), "rv64emu-blk1", 12) == 0, "slot1 serial");
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == 2u, "slot1 raised IRQ 2");
    rv64_phys_write(&cpu, blk1 + 0x064, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 2);

    memset(rv64_ram_ptr(&cpu, 0x80054000ull, 512), 0, 512);
    memcpy(rv64_ram_ptr(&cpu, 0x80054000ull, 32), "PERSIST-VDB-OK", sizeof("PERSIST-VDB-OK"));
    submit_blk_req(&cpu, blk1, 0x80050000ull, 0x80051000ull, 0x80053000ull, 0x80054000ull, 0x80055000ull, 1, 3, 512, 0, 1);
    CHECK(rv64_phys_read(&cpu, 0x80055000ull, 1, &v) && v == 0u, "slot1 write OK");
    CHECK(strcmp((char *)(g_disk2 + 3 * 512), "PERSIST-VDB-OK") == 0, "slot1 write reached backend");
    rv64_phys_write(&cpu, blk1 + 0x064, 4, 1);
    rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 2);

    memset(rv64_ram_ptr(&cpu, 0x80054000ull, 512), 0, 512);
    submit_blk_req(&cpu, blk1, 0x80050000ull, 0x80051000ull, 0x80053000ull, 0x80054000ull, 0x80055000ull, 0, 3, 512, 2, 2);
    CHECK(rv64_phys_read(&cpu, 0x80055000ull, 1, &v) && v == 0u, "slot1 read OK");
    CHECK(strcmp((char *)rv64_ram_ptr(&cpu, 0x80054000ull, 32), "PERSIST-VDB-OK") == 0, "slot1 readback OK");
    rv64_phys_write(&cpu, blk1 + 0x064, 4, 1);
    rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 2);
    CHECK((cpu.mip & RV64_MIP_SEIP) == 0, "SEIP cleared after dual blk tests");
    printf("PASS: test_dual_virtio_blk_and_plic\n");
}

static void test_builtin_sbi_and_timer(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true); /* S-mode, built-in SBI */

    uint32_t p[16]; size_t n = 0;
    /* Probe SBI Base spec version: a7=0x10, a6=0, ecall */
    p[n++] = addi(17, 0, 0x10);
    p[n++] = addi(16, 0, 0);
    p[n++] = 0x00000073u; /* ecall -> a0=0 (OK), a1=0x01000000 (v1.0) */
    /* Legacy console putchar 'Z': a7=1, a0='Z', ecall */
    p[n++] = addi(17, 0, 1);
    p[n++] = addi(10, 0, 'Z');
    p[n++] = 0x00000073u;
    /* Legacy shutdown: a7=8, ecall */
    p[n++] = addi(17, 0, 8);
    p[n++] = 0x00000073u;

    emit32(&cpu, RV64_RAM_BASE, p, n);
    CHECK(rv64_run(&cpu, 50) == RV64_STATUS_POWEROFF, "SBI shutdown");
    uint8_t tx[8]; uint32_t tn = rv64_uart_pop_tx(&cpu, tx, sizeof(tx));
    CHECK(tn == 1 && tx[0] == 'Z', "SBI putchar 'Z'");
    printf("PASS: test_builtin_sbi_and_timer\n");
}

static uint32_t enc_fp_r4(uint32_t rs3, uint32_t fmt, uint32_t rs2, uint32_t rs1, uint32_t rm, uint32_t rd, uint32_t op) {
    return (rs3 << 27) | (fmt << 25) | (rs2 << 20) | (rs1 << 15) | (rm << 12) | (rd << 7) | op;
}

static void test_rv64fd(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    /* Ensure FS starts Initial (1) and SD == 0 */
    CHECK(((cpu.mstatus & RV64_MSTATUS_FS_MASK) >> RV64_MSTATUS_FS_SHFT) == 1ull, "FS initial");
    CHECK((cpu.mstatus & RV64_MSTATUS_SD) == 0ull, "SD initially 0");

    uint32_t p[64];
    size_t n = 0;
    /* Load int 3 -> f0 (double), int 4 -> f1 (double), compute sqrt(3*3 + 4*4) == 5.0 */
    p[n++] = addi(1, 0, 3);
    p[n++] = addi(2, 0, 4);
    p[n++] = enc_r(0x69u, 0, 1, 0, 0, 0x53u);          /* fcvt.d.w f0, x1 (3.0) */
    p[n++] = enc_r(0x69u, 0, 2, 0, 1, 0x53u);          /* fcvt.d.w f1, x2 (4.0) */
    p[n++] = enc_r(0x09u, 1, 1, 0, 2, 0x53u);          /* fmul.d f2, f1, f1 (16.0) */
    p[n++] = enc_fp_r4(2, 1, 0, 0, 0, 3, 0x43u);       /* fmadd.d f3, f0, f0, f2 (25.0) */
    p[n++] = enc_r(0x2Du, 0, 3, 0, 4, 0x53u);          /* fsqrt.d f4, f3 (5.0) */
    p[n++] = enc_r(0x61u, 0, 4, 0, 3, 0x53u);          /* fcvt.w.d x3, f4 (5) */
    /* Test F->D and NaN-boxing via single-precision FMUL.S */
    p[n++] = enc_r(0x68u, 0, 1, 0, 5, 0x53u);          /* fcvt.s.w f5, x1 (3.0f) */
    p[n++] = enc_r(0x08u, 5, 5, 0, 6, 0x53u);          /* fmul.s f6, f5, f5 (9.0f) */
    p[n++] = enc_r(0x60u, 0, 6, 0, 4, 0x53u);          /* fcvt.w.s x4, f6 (9) */
    /* Test FCLASS.D on 5.0 -> positive normal (bit 6 = 0x40) */
    p[n++] = enc_r(0x71u, 0, 4, 1, 5, 0x53u);          /* fclass.d x5, f4 */
    /* Test FEQ.D (5.0 == 5.0 -> 1) and FLT.D (3.0 < 4.0 -> 1) */
    p[n++] = enc_r(0x51u, 4, 4, 2, 6, 0x53u);          /* feq.d x6, f4, f4 */
    p[n++] = enc_r(0x51u, 1, 0, 1, 7, 0x53u);          /* flt.d x7, f0, f1 */
    /* Store/load double through RAM: x8 = 0x80000400 */
    p[n++] = addi(8, 0, 1);
    p[n++] = slli(8, 8, 31);
    p[n++] = addi(8, 8, 0x400);
    p[n++] = enc_s(0, 4, 8, 3, 0x27u);                 /* fsd f4, 0(x8) */
    p[n++] = enc_i(0, 8, 3, 8, 0x07u);                 /* fld f8, 0(x8) */
    p[n++] = enc_r(0x71u, 0, 8, 0, 9, 0x53u);          /* fmv.x.d x9, f8 */
    /* Test FDIV.D by zero sets DZ flag (bit 3) */
    p[n++] = enc_r(0x79u, 0, 0, 0, 9, 0x53u);          /* fmv.d.x f9, x0 (0.0) */
    p[n++] = enc_r(0x0Du, 9, 0, 0, 10, 0x53u);         /* fdiv.d f10, f0, f9 (+inf, DZ) */
    p[n++] = enc_r(0x71u, 0, 10, 1, 10, 0x53u);        /* fclass.d x10, f10 -> bit 7 (0x80) */
    poweroff_seq(p, &n);

    emit32(&cpu, RV64_RAM_BASE, p, n);
    CHECK(rv64_run(&cpu, 200) == RV64_STATUS_POWEROFF, "RV64FD poweroff");
    CHECK(cpu.regs[3] == 5ull, "sqrt(3^2 + 4^2) == 5.0");
    CHECK(cpu.regs[4] == 9ull, "3.0f * 3.0f == 9.0f");
    CHECK((cpu.fregs[6] >> 32) == 0xFFFFFFFFull, "F32 NaN-boxing");
    CHECK(cpu.regs[5] == (1ull << 6), "FCLASS.D positive normal");
    CHECK(cpu.regs[6] == 1ull && cpu.regs[7] == 1ull, "FEQ.D and FLT.D");
    CHECK(cpu.regs[9] == 0x4014000000000000ull, "FSD/FLD/FMV.X.D 5.0 IEEE-754 bits");
    CHECK(cpu.regs[10] == (1ull << 7), "FDIV.D 3/0 == +inf");
    CHECK((cpu.fcsr & (1u << 3)) != 0, "DZ flag set on div-by-zero");
    CHECK(((cpu.mstatus & RV64_MSTATUS_FS_MASK) >> RV64_MSTATUS_FS_SHFT) == 3ull, "FS dirty");
    CHECK((cpu.mstatus & RV64_MSTATUS_SD) != 0ull, "SD bit set");
    printf("PASS: test_rv64fd\n");
}

static void test_dcache_fencei_and_tlb_gen(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_dcache_entry_t *dcache = (rv64_dcache_entry_t *)calloc(RV64_DCACHE_SIZE, sizeof(rv64_dcache_entry_t));
    CHECK(dcache != NULL, "alloc dcache");

    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_attach_dcache(&cpu, dcache);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    /* 1. Self-modifying code + FENCE.I invalidates dcache */
    uint64_t fn_pa = RV64_RAM_BASE + 0x1000ull;
    uint32_t fn_code[2];
    fn_code[0] = addi(10, 0, 1); /* return 1 initially */
    fn_code[1] = enc_i(0, 1, 0, 0, 0x67u); /* ret (jalr x0, x1, 0) */
    emit32(&cpu, fn_pa, fn_code, 2);

    uint32_t main_code[32];
    size_t n = 0;
    /* x5 = fn_pa */
    main_code[n++] = addi(5, 0, 1);
    main_code[n++] = slli(5, 5, 31);
    main_code[n++] = addi(5, 5, 0x400);
    main_code[n++] = addi(5, 5, 0x400);
    main_code[n++] = addi(5, 5, 0x400);
    main_code[n++] = addi(5, 5, 0x400);
    /* Call fn -> a0 = 1, save to x20 */
    main_code[n++] = enc_i(0, 5, 0, 1, 0x67u); /* jalr x1, x5, 0 */
    main_code[n++] = addi(20, 10, 0);
    /* Patch fn[0] to addi a0, x0, 42 */
    uint32_t patched = addi(10, 0, 42);
    main_code[n++] = lui(6, patched & 0xFFFFF000u);
    main_code[n++] = addi(6, 6, (int32_t)(patched & 0xFFFu));
    main_code[n++] = enc_s(0, 6, 5, 2, 0x23u); /* sw x6, 0(x5) */
    /* FENCE.I (opcode 0x0F, f3=1) */
    main_code[n++] = 0x0000100Fu;
    /* Call fn again -> a0 = 42, save to x21 */
    main_code[n++] = enc_i(0, 5, 0, 1, 0x67u);
    main_code[n++] = addi(21, 10, 0);
    poweroff_seq(main_code, &n);
    emit32(&cpu, RV64_RAM_BASE, main_code, n);

    CHECK(rv64_run(&cpu, 100) == RV64_STATUS_POWEROFF, "FENCE.I test poweroff");
    CHECK(cpu.regs[20] == 1ull, "first call returned 1");
    CHECK(cpu.regs[21] == 42ull, "patched call after FENCE.I returned 42");

    /* 2. Cross-page 32-bit instruction at offset 0xFFE..0x001 */
    rv64_reset(&cpu, RV64_RAM_BASE + 0x2FFEu, 0, true);
    uint32_t cross_insn = addi(7, 0, 99);
    rv64_phys_write(&cpu, RV64_RAM_BASE + 0x2FFEu, 2, cross_insn & 0xFFFFu);
    rv64_phys_write(&cpu, RV64_RAM_BASE + 0x3000ull, 2, cross_insn >> 16);
    uint32_t after_cross[8];
    size_t m = 0;
    poweroff_seq(after_cross, &m);
    emit32(&cpu, RV64_RAM_BASE + 0x3002ull, after_cross, m);
    CHECK(rv64_run(&cpu, 50) == RV64_STATUS_POWEROFF, "cross-page fetch poweroff");
    CHECK(cpu.regs[7] == 99ull, "cross-page 32-bit ADDI executed cleanly");

    /* 3. O(1) tlb_gen & icache_gen wraparound clears stale entries */
    cpu.i_tlb[0].gen = 0xFFFFFFFFu;
    cpu.tlb_gen = 0xFFFFFFFFu;
    dcache[0].gen = 0xFFFFFFFFu;
    cpu.icache_gen = 0xFFFFFFFFu;
    rv64_tlb_flush_all(&cpu);
    CHECK(cpu.tlb_gen == 1u && cpu.i_tlb[0].gen == 0u, "tlb_gen wraparound");
    CHECK(cpu.icache_gen == 1u && dcache[0].gen == 0u, "icache_gen wraparound");

    free(dcache);
    printf("PASS: test_dcache_fencei_and_tlb_gen\n");
}

static uint8_t g_last_tx_frame[1600];
static uint32_t g_last_tx_len = 0;
static void capture_net_tx(void *ud, const uint8_t *frame, uint32_t len) {
    (void)ud;
    g_last_tx_len = len <= sizeof(g_last_tx_frame) ? len : (uint32_t)sizeof(g_last_tx_frame);
    memcpy(g_last_tx_frame, frame, g_last_tx_len);
}

static void test_virtio_net_and_plic(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    g_last_tx_len = 0;
    rv64_attach_net(&cpu, NULL, capture_net_tx, NULL);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    const uint64_t net = RV64_VIRTIO_NET_BASE;
    uint64_t v = 0;
    CHECK(rv64_phys_read(&cpu, net + 0x000, 4, &v) && v == 0x74726976u, "net magic");
    CHECK(rv64_phys_read(&cpu, net + 0x004, 4, &v) && v == 2u, "net v2");
    CHECK(rv64_phys_read(&cpu, net + 0x008, 4, &v) && v == 1u, "net dev id=1");
    CHECK(rv64_phys_read(&cpu, net + 0x100, 1, &v) && v == 0x52u, "net mac[0]");
    CHECK(rv64_phys_read(&cpu, net + 0x105, 1, &v) && v == 0x56u, "net mac[5]");
    CHECK(rv64_phys_read(&cpu, net + 0x106, 2, &v) && v == 1u, "net link up");

    /* Enable PLIC IRQ 3 for S-mode */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 3 * 4, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x002080, 4, 1u << 3);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201000, 4, 0);

    /* Configure RX queue 0 */
    const uint64_t rx_desc = 0x80060000ull, rx_avail = 0x80061000ull, rx_used = 0x80062000ull, rx_buf = 0x80063000ull;
    rv64_phys_write(&cpu, net + 0x030, 4, 0);
    rv64_phys_write(&cpu, net + 0x038, 4, 16);
    rv64_phys_write(&cpu, net + 0x080, 4, (uint32_t)rx_desc);
    rv64_phys_write(&cpu, net + 0x090, 4, (uint32_t)rx_avail);
    rv64_phys_write(&cpu, net + 0x0A0, 4, (uint32_t)rx_used);
    rv64_phys_write(&cpu, net + 0x044, 4, 1);

    rv64_phys_write(&cpu, rx_desc + 0, 8, rx_buf);
    rv64_phys_write(&cpu, rx_desc + 8, 4, 1536);
    rv64_phys_write(&cpu, rx_desc + 12, 2, 2); /* WRITE */
    rv64_phys_write(&cpu, rx_avail + 4, 2, 0);
    rv64_phys_write(&cpu, rx_avail + 2, 2, 1);

    /* Inject RX Ethernet frame */
    uint8_t sample[60];
    memset(sample, 0xAA, sizeof(sample));
    sample[12] = 0x08; sample[13] = 0x06; /* ARP */
    CHECK(rv64_net_push_rx(&cpu, sample, sizeof(sample)), "net push_rx OK");
    CHECK(rv64_phys_read(&cpu, rx_used + 2, 2, &v) && v == 1u, "net rx used idx=1");
    CHECK(rv64_phys_read(&cpu, rx_buf + 10, 2, &v) && v == 1u, "net hdr num_buffers=1");
    CHECK(memcmp(rv64_ram_ptr(&cpu, rx_buf + 12, sizeof(sample)), sample, sizeof(sample)) == 0, "net rx payload");
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == 3u, "net raised IRQ 3");
    rv64_phys_write(&cpu, net + 0x064, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 3);

    /* Configure TX queue 1 */
    const uint64_t tx_desc = 0x80070000ull, tx_avail = 0x80071000ull, tx_used = 0x80072000ull, tx_buf = 0x80073000ull;
    rv64_phys_write(&cpu, net + 0x030, 4, 1);
    rv64_phys_write(&cpu, net + 0x038, 4, 16);
    rv64_phys_write(&cpu, net + 0x080, 4, (uint32_t)tx_desc);
    rv64_phys_write(&cpu, net + 0x090, 4, (uint32_t)tx_avail);
    rv64_phys_write(&cpu, net + 0x0A0, 4, (uint32_t)tx_used);
    rv64_phys_write(&cpu, net + 0x044, 4, 1);

    uint8_t *txp = rv64_ram_ptr(&cpu, tx_buf, 12 + 42);
    memset(txp, 0, 12);
    for (int i = 0; i < 42; ++i) txp[12 + i] = (uint8_t)(0x20 + i);
    rv64_phys_write(&cpu, tx_desc + 0, 8, tx_buf);
    rv64_phys_write(&cpu, tx_desc + 8, 4, 12 + 42);
    rv64_phys_write(&cpu, tx_desc + 12, 2, 0);
    rv64_phys_write(&cpu, tx_avail + 4, 2, 0);
    rv64_phys_write(&cpu, tx_avail + 2, 2, 1);
    rv64_phys_write(&cpu, net + 0x050, 4, 1); /* notify queue 1 (TX) */

    CHECK(g_last_tx_len == 42u && g_last_tx_frame[0] == 0x20u && g_last_tx_frame[41] == (uint8_t)(0x20 + 41), "net tx frame");
    CHECK(rv64_phys_read(&cpu, tx_used + 2, 2, &v) && v == 1u, "net tx used idx=1");
    printf("PASS: test_virtio_net_and_plic\n");
}

static void test_simple_framebuffer(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    uint8_t *fb = (uint8_t *)calloc(1, (size_t)RV64_FB_SIZE);
    CHECK(fb != NULL, "alloc fb");

    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_attach_fb(&cpu, fb, RV64_FB_SIZE, RV64_FB_DEFAULT_W, RV64_FB_DEFAULT_H);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);
    cpu.fb_dirty = false;

    uint64_t v = 0;
    CHECK(rv64_phys_write(&cpu, RV64_FB_BASE + 4, 4, 0x0038BDF8u), "fb write pixel");
    CHECK(cpu.fb_dirty == true, "fb_dirty set on write");
    CHECK(rv64_phys_read(&cpu, RV64_FB_BASE + 4, 4, &v) && v == 0x0038BDF8u, "fb readback pixel");
    CHECK(!rv64_phys_write(&cpu, RV64_FB_BASE + RV64_FB_SIZE, 4, 1), "fb OOB write rejected");

    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);
    CHECK(rv64_phys_read(&cpu, RV64_FB_BASE + 4, 4, &v) && v == 0u, "fb cleared on reset");
    CHECK(cpu.fb_dirty == true, "fb_dirty set on reset");

    free(fb);
    printf("PASS: test_simple_framebuffer\n");
}

static void read_input_cfg_str(rv64_state_t *cpu, uint64_t base, uint8_t sel, uint8_t subsel,
                               char *out, size_t cap, uint8_t *out_len) {
    rv64_phys_write(cpu, base + 0x100, 1, sel);
    rv64_phys_write(cpu, base + 0x101, 1, subsel);
    uint64_t sz = 0;
    rv64_phys_read(cpu, base + 0x102, 1, &sz);
    if (out_len) *out_len = (uint8_t)sz;
    size_t n = (size_t)sz < (cap - 1) ? (size_t)sz : (cap - 1);
    for (size_t i = 0; i < n; ++i) {
        uint64_t b = 0;
        rv64_phys_read(cpu, base + 0x108 + i, 1, &b);
        out[i] = (char)b;
    }
    out[n] = '\0';
}

static void test_virtio_input_and_plic(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_attach_input(&cpu, 0u, false); /* keyboard */
    rv64_attach_input(&cpu, 1u, true);  /* absolute tablet */
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    const uint64_t kbd = RV64_VIRTIO_INPUT_BASE;
    const uint64_t tab = RV64_VIRTIO_INPUT_BASE + RV64_VIRTIO_INPUT_SIZE;
    uint64_t v = 0;

    /* Probe MMIO v2 identity for both slots */
    CHECK(rv64_phys_read(&cpu, kbd + 0x000, 4, &v) && v == 0x74726976u, "kbd magic");
    CHECK(rv64_phys_read(&cpu, kbd + 0x004, 4, &v) && v == 2u, "kbd version=2");
    CHECK(rv64_phys_read(&cpu, kbd + 0x008, 4, &v) && v == 18u, "kbd device_id=18");
    CHECK(rv64_phys_read(&cpu, tab + 0x000, 4, &v) && v == 0x74726976u, "tab magic");
    CHECK(rv64_phys_read(&cpu, tab + 0x008, 4, &v) && v == 18u, "tab device_id=18");

    /* Check VIRTIO_F_VERSION_1 */
    rv64_phys_write(&cpu, kbd + 0x014, 4, 1);
    CHECK(rv64_phys_read(&cpu, kbd + 0x010, 4, &v) && v == 1u, "kbd F_VERSION_1");

    /* Check config strings, devids, prop_bits, ev_bits, abs_info */
    char buf[64];
    uint8_t sz = 0;
    read_input_cfg_str(&cpu, kbd, 0x01, 0, buf, sizeof(buf), &sz);
    CHECK(strcmp(buf, "rv64emu Keyboard") == 0, "kbd ID_NAME");
    read_input_cfg_str(&cpu, kbd, 0x02, 0, buf, sizeof(buf), &sz);
    CHECK(strcmp(buf, "rv64emu-kbd") == 0, "kbd ID_SERIAL");
    read_input_cfg_str(&cpu, tab, 0x01, 0, buf, sizeof(buf), &sz);
    CHECK(strcmp(buf, "rv64emu Tablet") == 0, "tab ID_NAME");
    read_input_cfg_str(&cpu, tab, 0x02, 0, buf, sizeof(buf), &sz);
    CHECK(strcmp(buf, "rv64emu-tablet") == 0, "tab ID_SERIAL");

    rv64_phys_write(&cpu, kbd + 0x100, 1, 0x03); /* ID_DEVIDS */
    rv64_phys_write(&cpu, kbd + 0x101, 1, 0);
    CHECK(rv64_phys_read(&cpu, kbd + 0x102, 1, &v) && v == 8u, "kbd devids len=8");
    CHECK(rv64_phys_read(&cpu, kbd + 0x108, 2, &v) && v == 0x0006u, "kbd BUS_VIRTUAL");

    rv64_phys_write(&cpu, tab + 0x100, 1, 0x10); /* PROP_BITS */
    rv64_phys_write(&cpu, tab + 0x101, 1, 0);
    CHECK(rv64_phys_read(&cpu, tab + 0x102, 1, &v) && v == 1u, "tab prop len=1");
    CHECK(rv64_phys_read(&cpu, tab + 0x108, 1, &v) && v == 0x02u, "tab INPUT_PROP_DIRECT");

    rv64_phys_write(&cpu, kbd + 0x100, 1, 0x11); /* EV_BITS */
    rv64_phys_write(&cpu, kbd + 0x101, 1, 0x01); /* EV_KEY */
    CHECK(rv64_phys_read(&cpu, kbd + 0x102, 1, &v) && v == 16u, "kbd EV_KEY len=16");
    CHECK(rv64_phys_read(&cpu, kbd + 0x108 + (30 >> 3), 1, &v) && (v & (1u << (30 & 7))), "kbd KEY_A set");

    rv64_phys_write(&cpu, tab + 0x100, 1, 0x11); /* EV_BITS */
    rv64_phys_write(&cpu, tab + 0x101, 1, 0x01); /* EV_KEY */
    CHECK(rv64_phys_read(&cpu, tab + 0x102, 1, &v) && v == 35u, "tab EV_KEY len=35");
    CHECK(rv64_phys_read(&cpu, tab + 0x108 + (0x110 >> 3), 1, &v) && (v & 0x07u) == 0x07u, "tab BTN_LEFT/RIGHT/MIDDLE");

    rv64_phys_write(&cpu, tab + 0x100, 1, 0x12); /* ABS_INFO */
    rv64_phys_write(&cpu, tab + 0x101, 1, 0x00); /* ABS_X */
    CHECK(rv64_phys_read(&cpu, tab + 0x102, 1, &v) && v == 20u, "tab ABS_INFO len=20");
    CHECK(rv64_phys_read(&cpu, tab + 0x108 + 4, 4, &v) && v == 32767u, "tab ABS_X max=32767");

    /* Enable PLIC IRQs 4 and 5 for S-mode context 1 */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 4u * 4u, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 5u * 4u, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x2080, 4, (1u << 4) | (1u << 5));
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201000, 4, 0);

    /* Configure keyboard eventq (queue 0) */
    const uint64_t k_desc = 0x80080000ull, k_avail = 0x80081000ull, k_used = 0x80082000ull, k_buf = 0x80083000ull;
    rv64_phys_write(&cpu, kbd + 0x030, 4, 0);
    rv64_phys_write(&cpu, kbd + 0x038, 4, 16);
    rv64_phys_write(&cpu, kbd + 0x080, 4, (uint32_t)k_desc);
    rv64_phys_write(&cpu, kbd + 0x090, 4, (uint32_t)k_avail);
    rv64_phys_write(&cpu, kbd + 0x0A0, 4, (uint32_t)k_used);
    rv64_phys_write(&cpu, kbd + 0x044, 4, 1);

    /* Two writable 8B eventq descriptors */
    for (uint32_t i = 0; i < 2; ++i) {
        rv64_phys_write(&cpu, k_desc + i * 16 + 0, 8, k_buf + i * 8);
        rv64_phys_write(&cpu, k_desc + i * 16 + 8, 4, 8);
        rv64_phys_write(&cpu, k_desc + i * 16 + 12, 2, 2); /* VIRTQ_DESC_F_WRITE */
        rv64_phys_write(&cpu, k_avail + 4 + i * 2, 2, (uint16_t)i);
    }
    rv64_phys_write(&cpu, k_avail + 2, 2, 2);

    /* Push KEY_A press + SYN_REPORT */
    CHECK(rv64_input_push_event(&cpu, 0u, 1u, 30u, 1u), "kbd push KEY_A");
    CHECK(rv64_input_push_event(&cpu, 0u, 0u, 0u, 0u), "kbd push SYN");
    CHECK(!rv64_input_push_event(&cpu, 0u, 1u, 30u, 0u), "kbd queue full returns false");
    CHECK(rv64_phys_read(&cpu, k_used + 2, 2, &v) && v == 2u, "kbd used idx=2");
    CHECK(rv64_phys_read(&cpu, k_buf + 0, 2, &v) && v == 1u, "kbd ev0 type=EV_KEY");
    CHECK(rv64_phys_read(&cpu, k_buf + 2, 2, &v) && v == 30u, "kbd ev0 code=KEY_A");
    CHECK(rv64_phys_read(&cpu, k_buf + 4, 4, &v) && v == 1u, "kbd ev0 value=1");
    CHECK(rv64_phys_read(&cpu, k_buf + 8, 2, &v) && v == 0u, "kbd ev1 type=EV_SYN");
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == 4u, "kbd raised IRQ 4");
    rv64_phys_write(&cpu, kbd + 0x064, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 4);

    /* Test keyboard statusq (queue 1, LED feedback) */
    const uint64_t ks_desc = 0x80084000ull, ks_avail = 0x80085000ull, ks_used = 0x80086000ull;
    rv64_phys_write(&cpu, kbd + 0x030, 4, 1);
    rv64_phys_write(&cpu, kbd + 0x038, 4, 8);
    rv64_phys_write(&cpu, kbd + 0x080, 4, (uint32_t)ks_desc);
    rv64_phys_write(&cpu, kbd + 0x090, 4, (uint32_t)ks_avail);
    rv64_phys_write(&cpu, kbd + 0x0A0, 4, (uint32_t)ks_used);
    rv64_phys_write(&cpu, kbd + 0x044, 4, 1);
    rv64_phys_write(&cpu, ks_avail + 4, 2, 0);
    rv64_phys_write(&cpu, ks_avail + 2, 2, 1);
    rv64_phys_write(&cpu, kbd + 0x050, 4, 1); /* notify statusq */
    CHECK(rv64_phys_read(&cpu, ks_used + 2, 2, &v) && v == 1u, "kbd statusq used idx=1");
    rv64_phys_write(&cpu, kbd + 0x064, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, 4);

    /* Configure tablet eventq (queue 0) */
    const uint64_t t_desc = 0x80090000ull, t_avail = 0x80091000ull, t_used = 0x80092000ull, t_buf = 0x80093000ull;
    rv64_phys_write(&cpu, tab + 0x030, 4, 0);
    rv64_phys_write(&cpu, tab + 0x038, 4, 16);
    rv64_phys_write(&cpu, tab + 0x080, 4, (uint32_t)t_desc);
    rv64_phys_write(&cpu, tab + 0x090, 4, (uint32_t)t_avail);
    rv64_phys_write(&cpu, tab + 0x0A0, 4, (uint32_t)t_used);
    rv64_phys_write(&cpu, tab + 0x044, 4, 1);
    for (uint32_t i = 0; i < 3; ++i) {
        rv64_phys_write(&cpu, t_desc + i * 16 + 0, 8, t_buf + i * 8);
        rv64_phys_write(&cpu, t_desc + i * 16 + 8, 4, 8);
        rv64_phys_write(&cpu, t_desc + i * 16 + 12, 2, 2);
        rv64_phys_write(&cpu, t_avail + 4 + i * 2, 2, (uint16_t)i);
    }
    rv64_phys_write(&cpu, t_avail + 2, 2, 3);

    CHECK(rv64_input_push_event(&cpu, 1u, 3u, 0u, 16384u), "tab push ABS_X");
    CHECK(rv64_input_push_event(&cpu, 1u, 3u, 1u, 8192u), "tab push ABS_Y");
    CHECK(rv64_input_push_event(&cpu, 1u, 1u, 0x110u, 1u), "tab push BTN_LEFT");
    CHECK(rv64_phys_read(&cpu, t_used + 2, 2, &v) && v == 3u, "tab used idx=3");
    CHECK(rv64_phys_read(&cpu, t_buf + 4, 4, &v) && v == 16384u, "tab ABS_X payload");
    CHECK(rv64_phys_read(&cpu, t_buf + 12, 4, &v) && v == 8192u, "tab ABS_Y payload");
    CHECK(rv64_phys_read(&cpu, t_buf + 18, 2, &v) && v == 0x110u, "tab BTN_LEFT code");
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == 5u, "tab raised IRQ 5");

    /* Verify rv64_reset preserves attached/is_tablet */
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);
    CHECK(cpu.input[0].attached && !cpu.input[0].is_tablet, "kbd preserved across reset");
    CHECK(cpu.input[1].attached && cpu.input[1].is_tablet, "tab preserved across reset");

    printf("PASS: test_virtio_input_and_plic\n");
}

static void test_goldfish_rtc(uint8_t *ram, uint64_t ram_size) {
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    /* 2026-12-27T15:00:00Z = 1798383600 s */
    const uint64_t base_ns = 1798383600ull * 1000000000ull;
    rv64_rtc_set_ns(&cpu, base_ns);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    /* Advance 2.5 seconds at 10 MHz = 25,000,000 ticks */
    rv64_advance_timer(&cpu, 25000000ull);
    uint64_t lo = 0, hi = 0;
    CHECK(rv64_phys_read(&cpu, RV64_RTC_BASE + 0x00, 4, &lo), "rtc read TIME_LOW");
    CHECK(rv64_phys_read(&cpu, RV64_RTC_BASE + 0x04, 4, &hi), "rtc read TIME_HIGH");
    uint64_t got_ns = (hi << 32) | lo;
    CHECK(got_ns == base_ns + 2500000000ull, "rtc advanced exactly 2.5s");

    /* Enable PLIC IRQ 11 and test alarm firing + clear */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + RV64_IRQ_RTC * 4u, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x2080, 4, 1u << RV64_IRQ_RTC);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201000, 4, 0);

    uint64_t alarm_ns = got_ns + 1000000000ull; /* +1s */
    rv64_phys_write(&cpu, RV64_RTC_BASE + 0x10, 4, 1); /* IRQ_ENABLED */
    rv64_phys_write(&cpu, RV64_RTC_BASE + 0x0C, 4, (uint32_t)(alarm_ns >> 32));
    rv64_phys_write(&cpu, RV64_RTC_BASE + 0x08, 4, (uint32_t)(alarm_ns & 0xFFFFFFFFull));
    uint64_t v = 0;
    CHECK(rv64_phys_read(&cpu, RV64_RTC_BASE + 0x18, 4, &v) && v == 1u, "rtc alarm armed");
    rv64_advance_timer(&cpu, 10000000ull); /* +1s */
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == RV64_IRQ_RTC, "rtc raised IRQ 11");
    rv64_phys_write(&cpu, RV64_RTC_BASE + 0x1C, 4, 1); /* CLEAR_INTERRUPT */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, RV64_IRQ_RTC);

    /* Test guest setting time via TIME_HIGH then TIME_LOW */
    const uint64_t new_ns = 1800000000ull * 1000000000ull;
    rv64_phys_write(&cpu, RV64_RTC_BASE + 0x04, 4, (uint32_t)(new_ns >> 32));
    rv64_phys_write(&cpu, RV64_RTC_BASE + 0x00, 4, (uint32_t)(new_ns & 0xFFFFFFFFull));
    CHECK(rv64_phys_read(&cpu, RV64_RTC_BASE + 0x00, 4, &lo), "rtc read new low");
    CHECK(rv64_phys_read(&cpu, RV64_RTC_BASE + 0x04, 4, &hi), "rtc read new high");
    CHECK(((hi << 32) | lo) == new_ns, "rtc set_time OK");

    printf("PASS: test_goldfish_rtc\n");
}

static void test_virtio_gpu_and_plic(uint8_t *ram, uint64_t ram_size) {
    static rv64_gpu_backing_t pool[RV64_GPU_MAX_BACKING];
    static uint8_t fb[64 * 48 * 4];
    static uint8_t cursor_rgba[RV64_GPU_CURSOR_MAX * RV64_GPU_CURSOR_MAX * 4];
    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_attach_fb(&cpu, fb, sizeof(fb), 64, 48);
    rv64_attach_gpu(&cpu, pool, RV64_GPU_MAX_BACKING);
    rv64_attach_gpu_cursor(&cpu, cursor_rgba);
    rv64_reset(&cpu, RV64_RAM_BASE, 0, true);

    const uint64_t gbase = RV64_VIRTIO_GPU_BASE;
    uint64_t v = 0;
    CHECK(rv64_phys_read(&cpu, gbase + 0x000, 4, &v) && v == 0x74726976u, "gpu magic");
    CHECK(rv64_phys_read(&cpu, gbase + 0x004, 4, &v) && v == 2u, "gpu version 2");
    CHECK(rv64_phys_read(&cpu, gbase + 0x008, 4, &v) && v == 16u, "gpu device id 16");
    rv64_phys_write(&cpu, gbase + 0x014, 4, 1u);
    CHECK(rv64_phys_read(&cpu, gbase + 0x010, 4, &v) && v == 1u, "gpu VIRTIO_F_VERSION_1");
    CHECK(rv64_phys_read(&cpu, gbase + 0x108, 4, &v) && v == 1u, "gpu num_scanouts=1");
    CHECK(rv64_phys_read(&cpu, gbase + 0x0B0, 4, &v) && v == 0xFFFFFFFFu, "gpu SHM len low absent");
    CHECK(rv64_phys_read(&cpu, gbase + 0x0B4, 4, &v) && v == 0xFFFFFFFFu, "gpu SHM len high absent");

    /* Enable PLIC IRQ 6 */
    rv64_phys_write(&cpu, RV64_PLIC_BASE + RV64_IRQ_VIRTIO_GPU * 4u, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x2080, 4, 1u << RV64_IRQ_VIRTIO_GPU);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201000, 4, 0);

    /* Configure controlq (0) and cursorq (1) */
    const uint64_t desc0 = 0x80040000ull, avail0 = 0x80041000ull, used0 = 0x80042000ull;
    const uint64_t desc1 = 0x80043000ull, avail1 = 0x80044000ull, used1 = 0x80045000ull;
    rv64_phys_write(&cpu, gbase + 0x030, 4, 0);
    rv64_phys_write(&cpu, gbase + 0x038, 4, 8);
    rv64_phys_write(&cpu, gbase + 0x080, 4, (uint32_t)desc0);
    rv64_phys_write(&cpu, gbase + 0x090, 4, (uint32_t)avail0);
    rv64_phys_write(&cpu, gbase + 0x0A0, 4, (uint32_t)used0);
    rv64_phys_write(&cpu, gbase + 0x044, 4, 1);
    rv64_phys_write(&cpu, gbase + 0x030, 4, 1);
    rv64_phys_write(&cpu, gbase + 0x038, 4, 8);
    rv64_phys_write(&cpu, gbase + 0x080, 4, (uint32_t)desc1);
    rv64_phys_write(&cpu, gbase + 0x090, 4, (uint32_t)avail1);
    rv64_phys_write(&cpu, gbase + 0x0A0, 4, (uint32_t)used1);
    rv64_phys_write(&cpu, gbase + 0x044, 4, 1);

    const uint64_t req_pa = 0x80050000ull, ext_pa = 0x80051000ull, resp_pa = 0x80052000ull;
    uint16_t aidx0 = 0, aidx1 = 0;

    /* Helper: submit 1-OUT + 1-IN (or 2-OUT + 1-IN when ext_len > 0) command to controlq */
    #define GPU_SEND_CTRL(req_len, ext_len, resp_len) do { \
        uint8_t *dp = rv64_ram_ptr(&cpu, desc0, 48); \
        *(uint64_t *)(dp + 0) = req_pa; *(uint32_t *)(dp + 8) = (req_len); \
        *(uint16_t *)(dp + 12) = 1u; *(uint16_t *)(dp + 14) = 1u; \
        if ((ext_len) > 0) { \
            *(uint64_t *)(dp + 16) = ext_pa; *(uint32_t *)(dp + 24) = (ext_len); \
            *(uint16_t *)(dp + 28) = 1u; *(uint16_t *)(dp + 30) = 2u; \
            *(uint64_t *)(dp + 32) = resp_pa; *(uint32_t *)(dp + 40) = (resp_len); \
            *(uint16_t *)(dp + 44) = 2u; *(uint16_t *)(dp + 46) = 0u; \
        } else { \
            *(uint64_t *)(dp + 16) = resp_pa; *(uint32_t *)(dp + 24) = (resp_len); \
            *(uint16_t *)(dp + 28) = 2u; *(uint16_t *)(dp + 30) = 0u; \
        } \
        memset(rv64_ram_ptr(&cpu, resp_pa, (resp_len)), 0, (resp_len)); \
        uint8_t *av = rv64_ram_ptr(&cpu, avail0, 20); \
        *(uint16_t *)(av + 4 + (aidx0 % 8) * 2) = 0; \
        aidx0++; *(uint16_t *)(av + 2) = aidx0; \
        rv64_phys_write(&cpu, gbase + 0x050, 4, 0); \
        uint64_t irq = 0; \
        CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &irq) && irq == RV64_IRQ_VIRTIO_GPU, "gpu IRQ 6"); \
        rv64_phys_write(&cpu, gbase + 0x064, 4, 1); \
        rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, RV64_IRQ_VIRTIO_GPU); \
    } while (0)

    uint8_t *req = rv64_ram_ptr(&cpu, req_pa, 64);
    uint8_t *ext = rv64_ram_ptr(&cpu, ext_pa, 64);
    uint8_t *resp = rv64_ram_ptr(&cpu, resp_pa, 512);

    /* 1. GET_DISPLAY_INFO */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0100u;
    GPU_SEND_CTRL(24, 0, 408);
    CHECK(*(uint32_t *)(resp + 0) == 0x1101u, "GET_DISPLAY_INFO OK");
    CHECK(*(uint32_t *)(resp + 24 + 8) == 64u && *(uint32_t *)(resp + 24 + 12) == 48u &&
          *(uint32_t *)(resp + 24 + 16) == 1u, "display info matches 64x48 enabled");

    /* 2. RESOURCE_CREATE_2D (id=1, R8G8B8X8_UNORM=134, 64x48) */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0101u;
    *(uint32_t *)(req + 24) = 1u;
    *(uint32_t *)(req + 28) = 134u;
    *(uint32_t *)(req + 32) = 64u;
    *(uint32_t *)(req + 36) = 48u;
    GPU_SEND_CTRL(40, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u, "RESOURCE_CREATE_2D OK");

    /* 3. RESOURCE_ATTACH_BACKING with 2 non-contiguous RAM chunks (6144 B each = 12288 B = 64x48x4) */
    const uint64_t pg0 = 0x80060000ull, pg1 = 0x80070000ull;
    uint8_t *p0 = rv64_ram_ptr(&cpu, pg0, 6144);
    uint8_t *p1 = rv64_ram_ptr(&cpu, pg1, 6144);
    for (uint32_t i = 0; i < 6144; i += 4) {
        /* R8G8B8X8: R=0x11, G=0x22, B=0x33 */
        p0[i] = 0x11; p0[i + 1] = 0x22; p0[i + 2] = 0x33; p0[i + 3] = 0x00;
        /* R8G8B8X8: R=0xAA, G=0x55, B=0x00 */
        p1[i] = 0xAA; p1[i + 1] = 0x55; p1[i + 2] = 0x00; p1[i + 3] = 0x00;
    }
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0106u;
    *(uint32_t *)(req + 24) = 1u;
    *(uint32_t *)(req + 28) = 2u; /* 2 entries */
    *(uint64_t *)(ext + 0) = pg0; *(uint32_t *)(ext + 8) = 6144u; *(uint32_t *)(ext + 12) = 0;
    *(uint64_t *)(ext + 16) = pg1; *(uint32_t *)(ext + 24) = 6144u; *(uint32_t *)(ext + 28) = 0;
    GPU_SEND_CTRL(32, 32, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && cpu.gpu.backing_used == 2u, "ATTACH_BACKING OK");

    /* 4. SET_SCANOUT (id=1, full 64x48) + verify R8G8B8X8 -> a8r8g8b8 swizzle across non-contiguous chunks */
    cpu.fb_dirty = false;
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0103u;
    *(uint32_t *)(req + 32) = 64u; *(uint32_t *)(req + 36) = 48u;
    *(uint32_t *)(req + 40) = 0u; *(uint32_t *)(req + 44) = 1u;
    GPU_SEND_CTRL(48, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && cpu.gpu.scanout_res_id == 1u && cpu.fb_dirty, "SET_SCANOUT OK");
    CHECK(fb[0] == 0x33 && fb[1] == 0x22 && fb[2] == 0x11 && fb[3] == 0xFF, "chunk0 swizzle OK");
    CHECK(fb[6144] == 0x00 && fb[6145] == 0x55 && fb[6146] == 0xAA && fb[6147] == 0xFF, "chunk1 swizzle OK");

    /* 5. Partial TRANSFER_TO_HOST_2D + RESOURCE_FLUSH */
    p0[0] = 0xFE; p0[1] = 0xDC; p0[2] = 0xBA; p0[3] = 0x00;
    cpu.fb_dirty = false;
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0105u;
    *(uint32_t *)(req + 24) = 0u; *(uint32_t *)(req + 28) = 0u;
    *(uint32_t *)(req + 32) = 1u; *(uint32_t *)(req + 36) = 1u;
    *(uint64_t *)(req + 40) = 0u; *(uint32_t *)(req + 48) = 1u;
    GPU_SEND_CTRL(56, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && fb[0] == 0xBA && fb[1] == 0xDC && fb[2] == 0xFE, "partial TRANSFER_TO_HOST_2D OK");
    cpu.fb_dirty = false;
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0104u;
    *(uint32_t *)(req + 32) = 1u; *(uint32_t *)(req + 36) = 1u;
    *(uint32_t *)(req + 40) = 1u;
    GPU_SEND_CTRL(48, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && cpu.fb_dirty, "RESOURCE_FLUSH OK");

    /* 6. cursorq UPDATE_CURSOR (with alpha preservation) + MOVE_CURSOR (zero fb_dirty) + hide */
    /* Create 2x2 B8G8R8A8 cursor resource id=2 */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0101u; *(uint32_t *)(req + 24) = 2u;
    *(uint32_t *)(req + 28) = 1u; *(uint32_t *)(req + 32) = 2u; *(uint32_t *)(req + 36) = 2u;
    GPU_SEND_CTRL(40, 0, 24);
    uint8_t *cp = rv64_ram_ptr(&cpu, 0x80080000ull, 16);
    /* Pixel (0,0): B=0x10, G=0x20, R=0x30, A=0x80; Pixel (1,0): transparent A=0x00 */
    cp[0] = 0x10; cp[1] = 0x20; cp[2] = 0x30; cp[3] = 0x80;
    cp[4] = 0x00; cp[5] = 0x00; cp[6] = 0x00; cp[7] = 0x00;
    cp[8] = 0xFF; cp[9] = 0xFF; cp[10] = 0xFF; cp[11] = 0xFF;
    cp[12] = 0x00; cp[13] = 0xFF; cp[14] = 0x00; cp[15] = 0xC0;
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0106u; *(uint32_t *)(req + 24) = 2u; *(uint32_t *)(req + 28) = 1u;
    *(uint64_t *)(ext + 0) = 0x80080000ull; *(uint32_t *)(ext + 8) = 16u; *(uint32_t *)(ext + 12) = 0;
    GPU_SEND_CTRL(32, 16, 24);

    /* UPDATE_CURSOR (id=2, pos=(10,20), hot=(1,1)) */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0300u;
    *(uint32_t *)(req + 24) = 0u; *(uint32_t *)(req + 28) = 10u; *(uint32_t *)(req + 32) = 20u;
    *(uint32_t *)(req + 40) = 2u; *(uint32_t *)(req + 44) = 1u; *(uint32_t *)(req + 48) = 1u;
    uint8_t *dp1 = rv64_ram_ptr(&cpu, desc1, 32);
    *(uint64_t *)(dp1 + 0) = req_pa; *(uint32_t *)(dp1 + 8) = 56; *(uint16_t *)(dp1 + 12) = 1u; *(uint16_t *)(dp1 + 14) = 1u;
    *(uint64_t *)(dp1 + 16) = resp_pa; *(uint32_t *)(dp1 + 24) = 24; *(uint16_t *)(dp1 + 28) = 2u; *(uint16_t *)(dp1 + 30) = 0u;
    memset(resp, 0, 24);
    uint8_t *av1 = rv64_ram_ptr(&cpu, avail1, 20);
    *(uint16_t *)(av1 + 4 + (aidx1 % 8) * 2) = 0;
    aidx1++; *(uint16_t *)(av1 + 2) = aidx1;
    rv64_phys_write(&cpu, gbase + 0x050, 4, 1);
    CHECK(rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v) && v == RV64_IRQ_VIRTIO_GPU, "cursorq IRQ 6");
    rv64_phys_write(&cpu, gbase + 0x064, 4, 1);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, RV64_IRQ_VIRTIO_GPU);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u, "cursorq UPDATE_CURSOR ack OK");
    CHECK(cpu.gpu.cursor_visible && cpu.gpu.cursor_img_dirty && cpu.gpu.cursor_pos_dirty &&
          cpu.gpu.cursor_w == 2u && cpu.gpu.cursor_h == 2u &&
          cpu.gpu.cursor_x == 10 && cpu.gpu.cursor_y == 20 &&
          cpu.gpu.cursor_hot_x == 1u && cpu.gpu.cursor_hot_y == 1u, "cursor state updated");
    CHECK(cursor_rgba[0] == 0x30 && cursor_rgba[1] == 0x20 && cursor_rgba[2] == 0x10 && cursor_rgba[3] == 0x80 &&
          cursor_rgba[7] == 0x00 && cursor_rgba[15] == 0xC0, "cursor RGBA alpha preserved");

    /* MOVE_CURSOR updates pos ONLY without dirtying image or main fb */
    cpu.gpu.cursor_img_dirty = false;
    cpu.gpu.cursor_pos_dirty = false;
    cpu.fb_dirty = false;
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0301u;
    *(uint32_t *)(req + 24) = 0u; *(uint32_t *)(req + 28) = (uint32_t)-4; *(uint32_t *)(req + 32) = 33u;
    *(uint16_t *)(av1 + 4 + (aidx1 % 8) * 2) = 0;
    aidx1++; *(uint16_t *)(av1 + 2) = aidx1;
    rv64_phys_write(&cpu, gbase + 0x050, 4, 1);
    rv64_phys_write(&cpu, gbase + 0x064, 4, 1);
    rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, RV64_IRQ_VIRTIO_GPU);
    CHECK(!cpu.gpu.cursor_img_dirty && !cpu.fb_dirty && cpu.gpu.cursor_pos_dirty &&
          cpu.gpu.cursor_x == -4 && cpu.gpu.cursor_y == 33, "MOVE_CURSOR pos-only zero fb_dirty");

    /* UPDATE_CURSOR res_id=0 hides cursor */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0300u; *(uint32_t *)(req + 40) = 0u;
    *(uint16_t *)(av1 + 4 + (aidx1 % 8) * 2) = 0;
    aidx1++; *(uint16_t *)(av1 + 2) = aidx1;
    rv64_phys_write(&cpu, gbase + 0x050, 4, 1);
    rv64_phys_write(&cpu, gbase + 0x064, 4, 1);
    rv64_phys_read(&cpu, RV64_PLIC_BASE + 0x201004, 4, &v);
    rv64_phys_write(&cpu, RV64_PLIC_BASE + 0x201004, 4, RV64_IRQ_VIRTIO_GPU);
    CHECK(!cpu.gpu.cursor_visible && cpu.gpu.cursor_img_dirty, "UPDATE_CURSOR(0) hides cursor");

    /* Unref cursor resource id=2 cleanly */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0102u; *(uint32_t *)(req + 24) = 2u;
    GPU_SEND_CTRL(32, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && cpu.gpu.backing_used == 2u, "unref cursor res frees its backing");

    /* 7. Unknown command returns RESP_ERR_UNSPEC */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0999u;
    GPU_SEND_CTRL(24, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1200u, "unknown gpu cmd returns ERR_UNSPEC");

    /* 8. DETACH + UNREF + SET_SCANOUT(0) frees backing pool cleanly */
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0107u; *(uint32_t *)(req + 24) = 1u;
    GPU_SEND_CTRL(32, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && cpu.gpu.backing_used == 0u, "DETACH_BACKING freed pool");
    memset(req, 0, 64);
    *(uint32_t *)(req + 0) = 0x0102u; *(uint32_t *)(req + 24) = 1u;
    GPU_SEND_CTRL(32, 0, 24);
    CHECK(*(uint32_t *)(resp + 0) == 0x1100u && cpu.gpu.scanout_res_id == 0u, "UNREF cleared scanout");

    #undef GPU_SEND_CTRL
    printf("PASS: test_virtio_gpu_and_plic\n");
}

int main(void) {
    uint64_t ram_size = 2u * 1024u * 1024u;
    uint8_t *ram = (uint8_t *)calloc(1, (size_t)ram_size);
    CHECK(ram != NULL, "alloc RAM");

    test_rv64i_m_a(ram, ram_size);
    test_rv64c(ram, ram_size);
    test_rv64fd(ram, ram_size);
    test_sv39_mmu(ram, ram_size);
    test_virtio_blk_and_plic(ram, ram_size);
    test_dual_virtio_blk_and_plic(ram, ram_size);
    test_virtio_net_and_plic(ram, ram_size);
    test_simple_framebuffer(ram, ram_size);
    test_virtio_input_and_plic(ram, ram_size);
    test_virtio_gpu_and_plic(ram, ram_size);
    test_goldfish_rtc(ram, ram_size);
    test_builtin_sbi_and_timer(ram, ram_size);
    test_dcache_fencei_and_tlb_gen(ram, ram_size);

    free(ram);
    printf("ALL RV64 TESTS PASSED!\n");
    return 0;
}
