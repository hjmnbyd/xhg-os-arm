/* XHG OS ARM — v0.5：迷你 shell（C 读行 + 命令解析）
 * 机型：QEMU aarch64 virt；装载点 0x40080000（-kernel ELF 直启）
 * PL011 UART 基址 0x09000000：
 *   写 DR 前查 FR.TXFF（bit5）为 0；读 DR 前查 FR.RXFE（bit4）为 0（0=有数据）
 *
 * v0.5：kernel_main 升级为 shell 主循环（help/ver/echo/clear），串口驱动不变
 * 遗产：v0.4 C 环境（.bss 清零 + AAPCS 传参）、v0.3 RX 路径（uart_getc）
 */
.section .text
.global _start
.global uart_puts
.global uart_putc
.global uart_getc
.global uart_puthex8
.global read_cntfrq
.global read_cntpct
.global hang

// ---- 寄存器常量 ----
.equ UART_BASE, 0x09000000
.equ DR,   0x0
.equ FR,   0x18
.equ TXFF, 5
.equ RXFE, 4

// 异常类别（ESR.EC，高 32 位中的 bit[31:26]）
.equ ESR_EC_SHIFT, 26
.equ ESR_EC_MASK,  0x3F

_start:
    // ---- 1. 先设栈（踩坑：uart_puts 会压栈，栈没设就调用会触发异常死循环）----
    ldr  x28, =__stack_top
    mov  sp, x28

    // ---- 2. 串口问候 ----
    ldr  x0, =msg_hello
    bl   uart_puts

    // ---- 3. 装载异常向量表 ----
    ldr  x27, =vectors
    msr  vbar_el1, x27
    isb

    // ---- 4. 验证：故意执行未定义指令，验证向量表接得住 ----
    .word 0xFFFFFFFF          // 未定义指令 → 走 vector_el1_sync_undef

    ldr  x0, =msg_fail
    bl   uart_puts
    bl   hang

// ---- 异常处理路径：从向量表跳回来 ----
exc_taken:
    ldr  x0, =msg_exc
    bl   uart_puts
    lsr  w0, w26, #ESR_EC_SHIFT
    and  w0, w0, #ESR_EC_MASK
    bl   uart_puthex8
    ldr  x0, =msg_nl
    bl   uart_puts

    // v0.4：向量表验证通过后，清零 .bss，跳入 C 内核
    ldr  x0, =__bss_start
    ldr  x1, =__bss_end
    b    clear_bss
clear_loop:
    strb wzr, [x0], #1        // 逐字节清零，不依赖对齐
clear_bss:
    cmp  x0, x1
    blo  clear_loop

    bl   kernel_main           // C 环境首个内核函数，不返回

    ldr  x0, =msg_fail
    bl   uart_puts
    bl   hang

// ---- 死循环 ----
hang:
    wfe
    b    hang

// ---- read_cntfrq：返回 x0 = 通用定时器频率（CNTFRQ_EL0）----
read_cntfrq:
    mrs  x0, cntfrq_el0
    ret

// ---- read_cntpct：返回 x0 = 系统计数器当前值（CNTPCT_EL0）----
read_cntpct:
    mrs  x0, cntpct_el0
    ret

// ---- uart_puts：x0 = 以 0 结尾的字符串地址 ----
uart_puts:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x2, =UART_BASE
up_loop:
    ldrb w3, [x0], #1
    cbz  w3, up_done
up_wait:
    ldur w4, [x2, #FR]
    tbnz w4, #TXFF, up_wait
    str  w3, [x2, #DR]
    b    up_loop
up_done:
    ldp  x29, x30, [sp], #16
    ret

// ---- uart_putc：w0 = 单个字符 ----
uart_putc:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x2, =UART_BASE
uc_wait:
    ldur w4, [x2, #FR]
    tbnz w4, #TXFF, uc_wait
    str  w0, [x2, #DR]
    ldp  x29, x30, [sp], #16
    ret

// ---- uart_getc：轮询等待，返回 w0 = 收到的字符 ----
uart_getc:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x2, =UART_BASE
gc_wait:
    ldur w4, [x2, #FR]
    tbnz w4, #RXFE, gc_wait   // RXFE=1 表示 FIFO 空，继续等
    ldur w0, [x2, #DR]         // RXFE=0，读 DR
    and  w0, w0, #0xFF         // 只取低 8 位
    ldp  x29, x30, [sp], #16
    ret

// ---- uart_puthex8：w0 = 要打印的 8 位十六进制（打印 2 个字符，AAPCS 第一参数）----
uart_puthex8:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x2, =UART_BASE
    ubfx w3, w0, #4, #4
    bl   hex_nibble
    ubfx w3, w0, #0, #4
    bl   hex_nibble
    ldp  x29, x30, [sp], #16
    ret
hex_nibble:
    cmp  w3, #10
    blo  hn_digit
    add  w3, w3, #'A' - 10
    b    hn_emit
hn_digit:
    add  w3, w3, #'0'
hn_emit:
    ldr  x5, =UART_BASE
hn_wait:
    ldur w4, [x5, #FR]
    tbnz w4, #TXFF, hn_wait
    str  w3, [x5, #DR]
    ret

// ---- 异常向量表：EL1 全套 16 项，每项 0x80 字节 ----
.macro VEC offset, kind
    .balign 0x80
    .if \kind == 0      // sync
    mov  x25, #\offset
    mrs  x26, esr_el1
    b    exc_taken
    .elseif \kind == 1  // irq
    mov  x25, #\offset
    mov  x26, #0
    b    exc_taken
    .elseif \kind == 2  // fiq
    mov  x25, #\offset
    mov  x26, #0
    b    exc_taken
    .else               // serror
    mov  x25, #\offset
    mov  x26, #0
    b    exc_taken
    .endif
.endm

.balign 0x800
vectors:
    VEC 0x000, 0
    VEC 0x080, 1
    VEC 0x100, 2
    VEC 0x180, 3
    VEC 0x200, 0
    VEC 0x280, 1
    VEC 0x300, 2
    VEC 0x380, 3
    VEC 0x400, 0
    VEC 0x480, 1
    VEC 0x500, 2
    VEC 0x580, 3
    VEC 0x600, 0
    VEC 0x680, 1
    VEC 0x700, 2
    VEC 0x780, 3

.section .rodata
msg_hello:   .ascii "XHG OS ARM64: hello from PL011!\n"
             .byte 0
msg_exc:     .ascii "EXC taken, EC="
             .byte 0
msg_nl:      .ascii "\n"
             .byte 0
msg_fail:    .ascii "FAIL: kernel_main returned!\n"
             .byte 0
