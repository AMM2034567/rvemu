#include "rv32emu.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <conio.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#endif

static uint64_t now_us(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq = {0};
    LARGE_INTEGER counter;
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    QueryPerformanceCounter(&counter);
    return (uint64_t)((counter.QuadPart * 1000000ULL) / freq.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000ULL);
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
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        g_termios_saved = false;
    }
}

static void setup_term(void) {
    if (isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_orig_termios) == 0) {
        struct termios raw = g_orig_termios;
        raw.c_lflag &= ~(ECHO | ICANON);
        raw.c_iflag &= ~(ICRNL | IXON);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
        g_termios_saved = true;
        atexit(restore_term);
    }
}

static int poll_stdin_byte(void) {
    fd_set rfds;
    struct timeval tv = {0, 0};
    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);
    if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) > 0) {
        unsigned char c;
        if (read(STDIN_FILENO, &c, 1) == 1) {
            return (int)c;
        }
    }
    return -1;
}
#else
static DWORD g_orig_console_mode = 0;
static bool g_console_saved = false;

static void restore_term(void) {
    if (g_console_saved) {
        SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), g_orig_console_mode);
        g_console_saved = false;
    }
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
        if (c == 0 || c == 0xE0) {
            /* Extended key: drop second byte for simplicity */
            if (_kbhit()) (void)_getch();
            return -1;
        }
        return c & 0xFF;
    }
    return -1;
}
#endif

static void uart_tx_stdout(void *userdata, uint8_t ch) {
    (void)userdata;
    putchar((int)ch);
    fflush(stdout);
}

static uint8_t *read_file_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "error: cannot open '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        fprintf(stderr, "error: cannot size '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(f);
        fprintf(stderr, "error: out of memory reading '%s'\n", path);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (nread != (size_t)sz) {
        free(buf);
        fprintf(stderr, "error: short read on '%s'\n", path);
        return NULL;
    }
    *out_len = nread;
    return buf;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s <image.bin> [--dtb <file.dtb>] [--ram-mb <N>] [--max-insns <N>]\n"
            "\n"
            "Options:\n"
            "  --dtb <file.dtb>   Load Device Tree Blob at top of RAM (passed in a1)\n"
            "  --ram-mb <N>       Guest RAM size in MiB (default: 64)\n"
            "  --max-insns <N>    Stop after N instructions (0 = unlimited)\n"
            "  --no-raw           Do not switch terminal into raw mode\n"
            "\n"
            "Tip: press Ctrl-] (0x1d) to force-quit when in raw terminal mode.\n",
            prog);
}

int main(int argc, char **argv) {
    const char *img_path = NULL;
    const char *dtb_path = NULL;
    uint32_t ram_mb = 64u;
    uint64_t max_insns = 0;
    bool use_raw = true;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--dtb") == 0 && i + 1 < argc) {
            dtb_path = argv[++i];
        } else if (strcmp(argv[i], "--ram-mb") == 0 && i + 1 < argc) {
            ram_mb = (uint32_t)strtoul(argv[++i], NULL, 10);
            if (ram_mb == 0 || ram_mb > 1024u) {
                fprintf(stderr, "error: --ram-mb must be between 1 and 1024\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--max-insns") == 0 && i + 1 < argc) {
            max_insns = (uint64_t)strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--no-raw") == 0) {
            use_raw = false;
        } else if (!img_path) {
            img_path = argv[i];
        } else {
            fprintf(stderr, "error: unexpected argument '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (!img_path) {
        print_usage(argv[0]);
        return 1;
    }

    uint32_t ram_size = ram_mb * 1024u * 1024u;
    uint8_t *ram = (uint8_t *)calloc(1, ram_size);
    if (!ram) {
        fprintf(stderr, "error: failed to allocate %u MiB RAM\n", ram_mb);
        return 1;
    }

    size_t img_len = 0;
    uint8_t *img = read_file_all(img_path, &img_len);
    if (!img) {
        free(ram);
        return 1;
    }
    if (img_len > ram_size) {
        fprintf(stderr, "error: image (%zu bytes) exceeds RAM (%u bytes)\n", img_len, ram_size);
        free(img);
        free(ram);
        return 1;
    }

    size_t dtb_len = 0;
    uint8_t *dtb = NULL;
    uint32_t dtb_addr = 0;
    if (dtb_path) {
        dtb = read_file_all(dtb_path, &dtb_len);
        if (!dtb) {
            free(img);
            free(ram);
            return 1;
        }
        /* Place DTB near the top of RAM, 4 KiB aligned */
        uint32_t aligned = ((uint32_t)dtb_len + 4095u) & ~4095u;
        if (aligned >= ram_size || img_len > ram_size - aligned) {
            fprintf(stderr, "error: image + DTB do not fit in RAM\n");
            free(dtb);
            free(img);
            free(ram);
            return 1;
        }
        dtb_addr = RV32_RAM_BASE + ram_size - aligned;
    }

    rv32_state_t cpu;
    rv32_init(&cpu, ram, ram_size, RV32_RAM_BASE);
    rv32_set_uart_tx_callback(&cpu, uart_tx_stdout, NULL);

    rv32_load_bytes(&cpu, RV32_RAM_BASE, img, (uint32_t)img_len);
    if (dtb) {
        rv32_load_bytes(&cpu, dtb_addr, dtb, (uint32_t)dtb_len);
    }
    rv32_reset(&cpu, RV32_RAM_BASE, dtb_addr);

    if (use_raw) {
        setup_term();
    }

    uint64_t last_us = now_us();
    const uint32_t batch = 200000u;

    for (;;) {
        uint64_t cur_us = now_us();
        uint64_t elapsed_us = cur_us - last_us;
        last_us = cur_us;
        /* CLINT typically runs at 1 MHz (1 tick per microsecond) in mini-rv32ima DTBs */
        rv32_advance_timer(&cpu, elapsed_us);

        if (use_raw) {
            int ch;
            while ((ch = poll_stdin_byte()) >= 0) {
                if (ch == 0x1d) { /* Ctrl-] */
                    restore_term();
                    fprintf(stderr, "\n[rv32emu] aborted by user at pc=0x%08x\n", cpu.pc);
                    goto cleanup;
                }
                if (ch == '\r') {
                    rv32_uart_push_rx(&cpu, '\r');
                } else {
                    rv32_uart_push_rx(&cpu, (uint8_t)ch);
                }
            }
        }

        uint32_t run_count = batch;
        if (max_insns > 0) {
            uint64_t rem = max_insns - cpu.instret;
            if (rem == 0) {
                break;
            }
            if (rem < run_count) {
                run_count = (uint32_t)rem;
            }
        }

        rv32_status_t st = rv32_run(&cpu, run_count);
        if (st == RV32_STATUS_WFI) {
            host_sleep_ms(1);
        } else if (st == RV32_STATUS_POWEROFF) {
            restore_term();
            fprintf(stderr, "\n[rv32emu] guest poweroff\n");
            break;
        } else if (st == RV32_STATUS_REBOOT) {
            rv32_load_bytes(&cpu, RV32_RAM_BASE, img, (uint32_t)img_len);
            if (dtb) {
                rv32_load_bytes(&cpu, dtb_addr, dtb, (uint32_t)dtb_len);
            }
            rv32_reset(&cpu, RV32_RAM_BASE, dtb_addr);
            fprintf(stderr, "\n[rv32emu] guest reboot\n");
        } else if (st == RV32_STATUS_FAULT) {
            restore_term();
            fprintf(stderr,
                    "\n[rv32emu] FAULT pc=0x%08x cause=0x%08x tval=0x%08x instret=%llu\n",
                    cpu.fault_pc, cpu.fault_cause, cpu.fault_tval,
                    (unsigned long long)cpu.instret);
            free(dtb);
            free(img);
            free(ram);
            return 2;
        }
    }

cleanup:
    restore_term();
    free(dtb);
    free(img);
    free(ram);
    return 0;
}
