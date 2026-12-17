/* XHG OS ARM — 第一步：PL011 裸机串口 hello world
 * 机型：QEMU aarch64 virt；装载点 0x40080000（-kernel ELF 直启）
 * PL011 UART 基址 0x09000000：写 DR 前查 FR.TXFF（bit5）为 0
 */
.section .text
.global _start

_start:
    ldr x0, =0x09000000     // x0 = PL011 基址（立即数常量）
    ldr x1, =msg            // 显式装载消息指针（勿省）

next_char:
    ldrb w2, [x1], #1       // 取一个字符，指针后移
    cbz  w2, done           // 0 结尾
    // 等 TXFF=0（发送 FIFO 不满）
wait_tx:
    ldur w3, [x0, #0x18]    // FR
    tbnz w3, #5, wait_tx    // TXFF=1（FIFO 满）则继续等；=0 才放行
    str  w2, [x0, #0x0]     // 写 DR 发送
    b    next_char

done:
    wfe                     // 等事件，防跑飞
    b    done

.section .rodata
msg:    .ascii "XHG OS ARM64: hello from PL011!\n"
        .byte 0
