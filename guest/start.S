.section .text.init
.global _start

_start:
    /* Set up stack pointer near top of first 1 MiB of RAM */
    la sp, _stack_top

    /* Clear BSS */
    la t0, __bss_start
    la t1, __bss_end
1:
    bgeu t0, t1, 2f
    sw zero, 0(t0)
    addi t0, t0, 4
    j 1b
2:
    call main

    /* If main returns, power off via syscon */
    li t0, 0x11100000
    li t1, 0x5555
    sw t1, 0(t0)
3:
    wfi
    j 3b
