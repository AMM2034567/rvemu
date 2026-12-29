#include "rv64.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <conio.h>
#include <windows.h>
#else
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#endif

static uint64_t now_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER counter;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&counter);
    return (uint64_t)((counter.QuadPart * 1000000ULL) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
#endif
}

static uint64_t now_epoch_ns(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    const uint64_t win_to_unix_100ns = 116444736000000000ULL;
    return (t > win_to_unix_100ns) ? (t - win_to_unix_100ns) * 100ULL : 0ULL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

static void host_sleep_ms(uint32_t ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    usleep(ms * 1000u);
#endif
}

#ifndef _WIN32
static struct termios g_orig_termios;
static bool g_termios_saved = false;
static void restore_term(void) {
    if (g_termios_saved) { tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios); g_termios_saved = false; }
}
static void setup_term(void) {
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_orig_termios) == 0) {
        struct termios raw = g_orig_termios;
        raw.c_lflag &= ~(ECHO | ICANON);
        raw.c_iflag &= ~(ICRNL | IXON);
        raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        g_termios_saved = true;
        atexit(restore_term);
    }
}
static int poll_stdin_byte(void) {
    fd_set rfds; struct timeval tv = {0, 0};
    FD_ZERO(&rfds); FD_SET(STDIN_FILENO, &rfds);
    if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) > 0) {
        unsigned char c;
        if (read(STDIN_FILENO, &c, 1) == 1) return (int)c;
    }
    return -1;
}
#else
static DWORD g_orig_console_mode = 0;
static bool g_console_saved = false;
static void restore_term(void) {
    if (g_console_saved) { SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), g_orig_console_mode); g_console_saved = false; }
}
static void setup_term(void) {
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleMode(hin, &g_orig_console_mode)) {
        DWORD mode = g_orig_console_mode;
        mode &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
        mode |= ENABLE_VIRTUAL_TERMINAL_INPUT;
        SetConsoleMode(hin, mode);
        g_console_saved = true;
        atexit(restore_term);
    }
    DWORD out_mode = 0;
    if (GetConsoleMode(hout, &out_mode)) {
        SetConsoleMode(hout, out_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
}
static int poll_stdin_byte(void) {
    if (_kbhit()) {
        int c = _getch();
        if (c == 0 || c == 0xE0) { if (_kbhit()) (void)_getch(); return -1; }
        return c & 0xFF;
    }
    return -1;
}
#endif

static void uart_tx_stdout(void *ud, uint8_t ch) {
    (void)ud;
    putchar((int)ch);
    fflush(stdout);
}

/* FILE*-backed virtio-blk backend */
typedef struct {
    FILE *fp;
    bool ro;
} file_blk_ctx_t;

static bool file_blk_read(void *ud, uint64_t sector, uint8_t *buf, uint32_t count) {
    file_blk_ctx_t *ctx = (file_blk_ctx_t *)ud;
#ifdef _WIN32
    if (_fseeki64(ctx->fp, (__int64)(sector * 512ull), SEEK_SET) != 0) return false;
#else
    if (fseeko(ctx->fp, (off_t)(sector * 512ull), SEEK_SET) != 0) return false;
#endif
    return fread(buf, 512, count, ctx->fp) == count;
}

static bool file_blk_write(void *ud, uint64_t sector, const uint8_t *buf, uint32_t count) {
    file_blk_ctx_t *ctx = (file_blk_ctx_t *)ud;
    if (ctx->ro) return false;
#ifdef _WIN32
    if (_fseeki64(ctx->fp, (__int64)(sector * 512ull), SEEK_SET) != 0) return false;
#else
    if (fseeko(ctx->fp, (off_t)(sector * 512ull), SEEK_SET) != 0) return false;
#endif
    return fwrite(buf, 512, count, ctx->fp) == count;
}

static bool file_blk_flush(void *ud) {
    file_blk_ctx_t *ctx = (file_blk_ctx_t *)ud;
    return fflush(ctx->fp) == 0;
}

static FILE *open_file(const char *path, const char *mode) {
#ifdef _MSC_VER
    FILE *f = NULL;
    return (fopen_s(&f, path, mode) == 0) ? f : NULL;
#else
    return fopen(path, mode);
#endif
}

static uint8_t *read_file_all(const char *path, size_t *out_len) {
    FILE *f = open_file(path, "rb");
    if (!f) { fprintf(stderr, "error: cannot open '%s'\n", path); return NULL; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (nr != (size_t)sz) { free(buf); return NULL; }
    *out_len = nr;
    return buf;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s <kernel-Image> [--dtb <virt.dtb>] [--bios <fw_jump.bin>] "
            "[--initrd <initrd.cpio>] [--initrd-addr <hex>] "
            "[--disk <rootfs.img>] [--disk-ro] [--ram-mb <N>] [--max-insns <N>] [--no-raw]\n"
            "\n"
            "Without --bios: uses built-in minimal SBI and boots kernel in S-mode at 0x80200000.\n"
            "With --bios:    loads OpenSBI at 0x80000000 and kernel at 0x80200000.\n"
            "Tip: press Ctrl-] (0x1d) to force-quit in raw terminal mode.\n",
            prog);
}

int main(int argc, char **argv) {
    const char *img_path = NULL;
    const char *dtb_path = NULL;
    const char *bios_path = NULL;
    const char *initrd_path = NULL;
    uint64_t initrd_addr = RV64_RAM_BASE + 0x04000000ull; /* 64 MiB offset */
    const char *disk_path = NULL;
    bool disk_ro = false;
    uint32_t ram_mb = 128u;
    uint64_t max_insns = 0;
    bool use_raw = true;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]); return 0;
        } else if (strcmp(argv[i], "--dtb") == 0 && i + 1 < argc) {
            dtb_path = argv[++i];
        } else if (strcmp(argv[i], "--bios") == 0 && i + 1 < argc) {
            bios_path = argv[++i];
        } else if (strcmp(argv[i], "--initrd") == 0 && i + 1 < argc) {
            initrd_path = argv[++i];
        } else if (strcmp(argv[i], "--initrd-addr") == 0 && i + 1 < argc) {
            initrd_addr = (uint64_t)strtoull(argv[++i], NULL, 0);
        } else if (strcmp(argv[i], "--disk") == 0 && i + 1 < argc) {
            disk_path = argv[++i];
        } else if (strcmp(argv[i], "--disk-ro") == 0) {
            disk_ro = true;
        } else if (strcmp(argv[i], "--ram-mb") == 0 && i + 1 < argc) {
            ram_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (ram_mb < 4 || ram_mb > 1024u) {
                fprintf(stderr, "error: --ram-mb must be between 4 and 1024\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--max-insns") == 0 && i + 1 < argc) {
            max_insns = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--no-raw") == 0) {
            use_raw = false;
        } else if (!img_path) {
            img_path = argv[i];
        } else {
            fprintf(stderr, "error: unexpected arg '%s'\n", argv[i]);
            return 1;
        }
    }

    if (!img_path) { print_usage(argv[0]); return 1; }

    uint64_t ram_size = (uint64_t)ram_mb * 1024ull * 1024ull;
    uint8_t *ram = (uint8_t *)calloc(1, (size_t)ram_size);
    if (!ram) { fprintf(stderr, "error: cannot allocate %u MiB RAM\n", ram_mb); return 1; }

    size_t img_len = 0, bios_len = 0, dtb_len = 0, initrd_len = 0;
    uint8_t *img = read_file_all(img_path, &img_len);
    uint8_t *bios = bios_path ? read_file_all(bios_path, &bios_len) : NULL;
    uint8_t *dtb = dtb_path ? read_file_all(dtb_path, &dtb_len) : NULL;
    uint8_t *initrd = initrd_path ? read_file_all(initrd_path, &initrd_len) : NULL;
    if (!img || (bios_path && !bios) || (dtb_path && !dtb) || (initrd_path && !initrd)) {
        free(initrd); free(dtb); free(bios); free(img); free(ram); return 1;
    }

    uint64_t kernel_addr = RV64_RAM_BASE + 0x200000ull;
    uint64_t start_pc = bios ? RV64_RAM_BASE : kernel_addr;
    uint64_t dtb_addr = 0;

    rv64_state_t cpu;
    rv64_init(&cpu, ram, ram_size, RV64_RAM_BASE);
    rv64_dcache_entry_t *dcache = (rv64_dcache_entry_t *)calloc(RV64_DCACHE_SIZE, sizeof(rv64_dcache_entry_t));
    if (dcache) rv64_attach_dcache(&cpu, dcache);
    rv64_set_uart_tx_callback(&cpu, uart_tx_stdout, NULL);

    if (bios) {
        if (!rv64_load_bytes(&cpu, RV64_RAM_BASE, bios, bios_len)) {
            fprintf(stderr, "error: BIOS does not fit\n"); return 1;
        }
    }
    if (!rv64_load_bytes(&cpu, kernel_addr, img, img_len)) {
        fprintf(stderr, "error: kernel does not fit\n"); return 1;
    }
    if (initrd) {
        if (!rv64_load_bytes(&cpu, initrd_addr, initrd, initrd_len)) {
            fprintf(stderr, "error: initrd does not fit at 0x%llx\n", (unsigned long long)initrd_addr);
            return 1;
        }
    }
    if (dtb) {
        uint64_t aligned = ((uint64_t)dtb_len + 4095ull) & ~4095ull;
        dtb_addr = RV64_RAM_BASE + ram_size - aligned;
        if (!rv64_load_bytes(&cpu, dtb_addr, dtb, dtb_len)) {
            fprintf(stderr, "error: DTB does not fit\n"); return 1;
        }
    }

    file_blk_ctx_t blk_ctx = {0};
    if (disk_path) {
        blk_ctx.fp = open_file(disk_path, disk_ro ? "rb" : "r+b");
        if (!blk_ctx.fp) {
            fprintf(stderr, "error: cannot open disk '%s'\n", disk_path);
            return 1;
        }
        blk_ctx.ro = disk_ro;
#ifdef _WIN32
        _fseeki64(blk_ctx.fp, 0, SEEK_END);
        uint64_t disk_bytes = (uint64_t)_ftelli64(blk_ctx.fp);
#else
        fseeko(blk_ctx.fp, 0, SEEK_END);
        uint64_t disk_bytes = (uint64_t)ftello(blk_ctx.fp);
#endif
        rv64_blk_backend_t be = {
            .capacity_sectors = disk_bytes / 512ull,
            .read_only = disk_ro,
            .userdata = &blk_ctx,
            .read = file_blk_read,
            .write = file_blk_write,
            .flush = file_blk_flush,
        };
        rv64_attach_blk(&cpu, &be);
    }

    rv64_rtc_set_ns(&cpu, now_epoch_ns());
    rv64_reset(&cpu, start_pc, dtb_addr, bios == NULL);

    if (use_raw) setup_term();

    uint64_t last_us = now_us();
    const uint32_t batch = 200000u;

    for (;;) {
        uint64_t cur_us = now_us();
        rv64_advance_timer(&cpu, (cur_us - last_us) * 10ull); /* 10 MHz timebase (QEMU virt default) */
        last_us = cur_us;

        if (use_raw) {
            int ch;
            while ((ch = poll_stdin_byte()) >= 0) {
                if (ch == 0x1d) {
                    restore_term();
                    fprintf(stderr, "\n[rv64emu] aborted at pc=0x%llx\n", (unsigned long long)cpu.pc);
                    goto done;
                }
                rv64_uart_push_rx(&cpu, (uint8_t)ch);
            }
        }

        uint32_t run_count = batch;
        if (max_insns > 0) {
            if (cpu.instret >= max_insns) {
                restore_term();
                fprintf(stderr, "\n[rv64emu] hit max_insns=%llu pc=0x%llx priv=%u mie=0x%llx mip=0x%llx mstatus=0x%llx wfi=%d\n",
                        (unsigned long long)cpu.instret, (unsigned long long)cpu.pc, cpu.priv,
                        (unsigned long long)cpu.mie, (unsigned long long)cpu.mip,
                        (unsigned long long)cpu.mstatus, (int)cpu.wfi);
                break;
            }
            uint64_t rem = max_insns - cpu.instret;
            if (rem < run_count) run_count = (uint32_t)rem;
        }

        rv64_status_t st = rv64_run(&cpu, run_count);
        if (st == RV64_STATUS_WFI) {
            host_sleep_ms(1);
        } else if (st == RV64_STATUS_POWEROFF) {
            restore_term();
            fprintf(stderr, "\n[rv64emu] guest poweroff\n");
            break;
        } else if (st == RV64_STATUS_REBOOT) {
            if (bios) rv64_load_bytes(&cpu, RV64_RAM_BASE, bios, bios_len);
            rv64_load_bytes(&cpu, kernel_addr, img, img_len);
            if (initrd) rv64_load_bytes(&cpu, initrd_addr, initrd, initrd_len);
            if (dtb) rv64_load_bytes(&cpu, dtb_addr, dtb, dtb_len);
            rv64_rtc_set_ns(&cpu, now_epoch_ns());
    rv64_reset(&cpu, start_pc, dtb_addr, bios == NULL);
            fprintf(stderr, "\n[rv64emu] guest reboot\n");
        } else if (st == RV64_STATUS_FAULT) {
            restore_term();
            fprintf(stderr, "\n[rv64emu] FAULT pc=0x%llx cause=0x%llx tval=0x%llx instret=%llu\n",
                    (unsigned long long)cpu.fault_pc,
                    (unsigned long long)cpu.fault_cause,
                    (unsigned long long)cpu.fault_tval,
                    (unsigned long long)cpu.instret);
            break;
        }
    }

done:
    restore_term();
    if (blk_ctx.fp) fclose(blk_ctx.fp);
    free(initrd); free(dtb); free(bios); free(img); free(ram);
    return 0;
}
