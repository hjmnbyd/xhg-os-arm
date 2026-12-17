/* XHG OS ARM — v0.3：串口输入回显（RX 路径）
 * 机型：QEMU aarch64 virt；装载点 0x40080000（-kernel ELF 直启）
 * PL011 UART 基址 0x09000000：
 *   写 DR 前查 FR.TXFF（bit5）为 0；读 DR 前查 FR.RXFE（bit4）为 0（0=有数据）
 *
 * v0.3 新增：
 * 1. uart_getc：轮询 RXFE，读 DR 返回字符
 * 2. 回显主循环：提示符 "> "，逐字符回显；\r/\n 换行回显并重新出提示符
 * 3. 退格（0x08/0x7F）：回显 "\b \b" 抹掉上一个字符
 */
.section .text
.global _start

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
    lsr  w1, w26, #ESR_EC_SHIFT
    and  w1, w1, #ESR_EC_MASK
    bl   uart_puthex8
    ldr  x0, =msg_nl
    bl   uart_puts

    // v0.3：向量表验证通过后进入回显主循环
    ldr  x0, =msg_echo_on
    bl   uart_puts
    bl   prompt
echo_loop:
    bl   uart_getc            // w0 = 收到的字符
    // 回车或换行 → 换行 + 新提示符
    cmp  w0, #'\r'
    beq  echo_newline
    cmp  w0, #'\n'
    beq  echo_newline
    // 退格 → "\b \b"
    cmp  w0, #0x08
    beq  echo_backspace
    cmp  w0, #0x7F
    beq  echo_backspace
    // 普通字符直接回显
    bl   uart_putc
    b    echo_loop
echo_newline:
    ldr  x0, =msg_crlf
    bl   uart_puts
    bl   prompt
    b    echo_loop
echo_backspace:
    ldr  x0, =msg_bs
    bl   uart_puts
    b    echo_loop

// ---- prompt：打印 "> " ----
prompt:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x0, =msg_prompt
    bl   uart_puts
    ldp  x29, x30, [sp], #16
    ret

// ---- 死循环 ----
hang:
    wfe
    b    hang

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

// ---- uart_puthex8：w1 = 要打印的 8 位十六进制（打印 2 个字符）----
uart_puthex8:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x2, =UART_BASE
    ubfx w3, w1, #4, #4
    bl   hex_nibble
    ubfx w3, w1, #0, #4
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
msg_echo_on: .ascii "v0.3 echo online, type away:\n"
             .byte 0
msg_prompt:  .ascii "> "
             .byte 0
msg_crlf:    .ascii "\r\n"
             .byte 0
msg_bs:      .ascii "\b \b"
             .byte 0
msg_fail:    .ascii "FAIL: exception not taken!\n"
             .byte 0
