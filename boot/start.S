/* XHG OS ARM — v0.2：异常向量表 + 栈初始化，铺 C 环境
 * 机型：QEMU aarch64 virt；装载点 0x40080000（-kernel ELF 直启）
 * PL011 UART 基址 0x09000000：写 DR 前查 FR.TXFF（bit5）为 0
 *
 * v0.2 新增：
 * 1. 设置 EL1 栈指针（指向 .bss 末尾对齐 16 字节）
 * 2. 异常向量表（EL1 全套 16 项），任何异常打印向量号后停机
 * 3. 主动触发一次未对齐/未实现指令异常，验证向量表真的接得住
 * 4. 通过后打印 C 环境就绪标记
 */
.section .text
.global _start

// ---- 寄存器常量 ----
.equ UART_BASE, 0x09000000
.equ DR,   0x0
.equ FR,   0x18
.equ TXFF, 5

// 异常类别（ESR.EC，高 32 位中的 bit[31:26]）
.equ ESR_EC_SHIFT, 26
.equ ESR_EC_MASK,  0x3F

_start:
    // ---- 1. 先设栈（踩坑：uart_puts 会压栈，栈没设就调用会触发异常死循环）----
    ldr  x28, =__stack_top
    mov  sp, x28

    // ---- 2. 串口问候（v0.1 遗产，验证环境没坏）----
    ldr  x0, =msg_hello
    bl   uart_puts

    // ---- 3. 装载异常向量表 ----
    ldr  x27, =vectors
    msr  vbar_el1, x27
    isb

    // ---- 4. 验证：主动触发一次异常（未实现系统寄存器读取会进 Sync 异常）----
    // 读取一个 EL0 才能读的计时器（CNTV_CTL_EL0 在 EL1 读会触发异常，除非配置允许）
    // 更可控的做法：故意执行一条未定义指令
    .word 0xFFFFFFFF          // 未定义指令 → 走 vector_el1_sync_undef

    // 如果异常没接住（向量表坏了），不会走到这里
    ldr  x0, =msg_fail
    bl   uart_puts
    bl   hang

// ---- 异常处理路径：从向量表跳回来 ----
// x25 = 向量偏移（0x000/0x080/0x100/0x180），x26 = ESR
exc_taken:
    // 打印 "EXC: EC=xx\n"
    ldr  x0, =msg_exc
    bl   uart_puts
    lsr  w1, w26, #ESR_EC_SHIFT
    and  w1, w1, #ESR_EC_MASK
    bl   uart_puthex8
    ldr  x0, =msg_nl
    bl   uart_puts

    // 验证通过：打印 C 环境就绪
    ldr  x0, =msg_ready
    bl   uart_puts
    bl   hang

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

// ---- uart_puthex8：w1 = 要打印的 8 位十六进制（打印 2 个字符）----
uart_puthex8:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    ldr  x2, =UART_BASE
    // 高 4 位
    ubfx w3, w1, #4, #4
    bl   hex_nibble
    // 低 4 位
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
    // 等待并发送
    ldr  x5, =UART_BASE
hn_wait:
    ldur w4, [x5, #FR]
    tbnz w4, #TXFF, hn_wait
    str  w3, [x5, #DR]
    ret

// ---- 异常向量表：EL1 全套 16 项，每项 0x80 字节 ----
// 每项：记录向量偏移到 x25，读 ESR 到 x26，跳到 exc_taken
.macro VEC offset, kind
    .balign 0x80
    .if \kind == 0      // sync
    mov  x25, #\offset
    mrs  x26, esr_el1
    b    exc_taken
    .elseif \kind == 1  // irq
    mov  x25, #\offset
    mov  x26, #0        // IRQ 无 ESR，记 0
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
    // 当前异常（SP_EL0）
    VEC 0x000, 0
    VEC 0x080, 1
    VEC 0x100, 2
    VEC 0x180, 3
    // 当前异常（SP_ELx）
    VEC 0x200, 0
    VEC 0x280, 1
    VEC 0x300, 2
    VEC 0x380, 3
    // 低异常（SP_EL0）
    VEC 0x400, 0
    VEC 0x480, 1
    VEC 0x500, 2
    VEC 0x580, 3
    // 低异常（SP_ELx）
    VEC 0x600, 0
    VEC 0x680, 1
    VEC 0x700, 2
    VEC 0x780, 3

.section .rodata
msg_hello: .ascii "XHG OS ARM64: hello from PL011!\n"
           .byte 0
msg_exc:   .ascii "EXC taken, EC="
           .byte 0
msg_nl:    .ascii "\n"
           .byte 0
msg_ready: .ascii "vectors + stack OK, C env ready\n"
           .byte 0
msg_fail:  .ascii "FAIL: exception not taken!\n"
           .byte 0
