.syntax unified
.cpu cortex-a9
.arm
.section .text.entry, "ax"
.global _start
.type _start, %function
_start:
    cpsid if
    mrc p15, 0, r0, c1, c0, 0     @ inherited SCTLR for the report
    @ bootelf identity maps DDR. Clean the image and the future DMA area
    @ before using the flat, uncached address space. No return to U-Boot.
    ldr r1, =_start
    ldr r2, =__end
    tst r0, #4
    beq 2f
1:  mcr p15, 0, r1, c7, c14, 1   @ DCCIMVAC, 32 B cache line
    add r1, r1, #32
    cmp r1, r2
    blo 1b
    dsb sy
2:  ldr r3, =0xf8f02000          @ Zynq PL310
    ldr r4, [r3, #0x100]
    tst r4, #1
    beq 4f
    ldr r1, =_start
3:  str r1, [r3, #0x7f0]         @ clean and invalidate by PA
    add r1, r1, #32
    cmp r1, r2
    blo 3b
    mov r1, #0
    str r1, [r3, #0x730]         @ cache sync
4:  dsb sy
    bic r1, r0, #5                @ M=0, C=0
    mcr p15, 0, r1, c1, c0, 0
    isb
    ldr sp, =__end
    ldr r1, =__bss_start
    mov r3, #0
5:  str r3, [r1], #4
    cmp r1, r2
    blo 5b
    bl diag_main
6:  b 6b
.size _start, .-_start
