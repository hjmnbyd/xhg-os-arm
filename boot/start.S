/* XHG OS ARM — v0.13：同步异常恢复（数据中止裁决）+ 只读页保护
 * 机型：QEMU aarch64 virt；装载点 0x40080000（-kernel ELF 直启）
 * PL011 UART 基址 0x09000000：
 *   写 DR 前查 FR.TXFF（bit5）为 0；读 DR 前查 FR.RXFE（bit4）为 0（0=有数据）
 *
 * v0.8 新增：
 * 1. mmu_enable：装 MAIR/TCR/TTBR0 后置 SCTLR.M，恒等映射下开 MMU
 * 2. read_sctlr：shell 的 mmu 命令读回验证
 *
 * 遗产：v0.7 GIC+定时器中断、v0.6 uptime、v0.5 shell、v0.4 C 环境、v0.3 RX 路径
 */
.section .text.boot, "ax"
.global _start
.global boot_l1

// ---- 引导常量（与 link.ld / kernel.c 三处一致）----
.equ HIGH_BASE, 0xFFFFFF8000000000   /* 高 VA 基准：PA = VMA - HIGH_BASE（见 link.ld） */
.equ MAIR_VAL,  0x00000000004040FF   /* idx0 Normal WB, idx1 Device-nGnRE */
/* T0SZ=25 | IRGN0/ORGN0 WB | SH0 内共享 | T1SZ=25 | IRGN1/ORGN1 WB | SH1 内共享
 * | IPS=40 位；TG0/TG1 均 4KB（TG0=00，TG1=00），EPD1=0 允许 TTBR1 走表 */
.equ TCR_VAL,   ((25UL << 0) | (1UL << 8) | (1UL << 10) | (3UL << 12) | (25UL << 16) | (1UL << 24) | (1UL << 26) | (3UL << 28) | (2UL << 32))

// ---- 早期引导：物理地址运行，MMU 关闭 ----
// 此段不能用 bl/b 调用高 VA 代码（±128MB 分支范围装不下 5.5e11 的偏移），
// 也不能用 adrp 取高 VA 符号（±4GB 装不下），一律 ldr 绝对地址再减 HIGH_BASE 求 PA。
_start:
    // ---- 1. 清 .bss（PA = 高 VA - HIGH_BASE）----
    ldr  x1, =HIGH_BASE
    ldr  x0, =__bss_start
    sub  x0, x0, x1
    ldr  x2, =__bss_end
    sub  x2, x2, x1
1:  cmp  x0, x2
    b.hs 2f
    stp  xzr, xzr, [x0], #16
    b    1b
2:
    // ---- 2. 填早期一级表 boot_l1（TTBR0/TTBR1 共用一张表）----
    // [0]     = 设备区 1GB 块（PA 0，Device，AF+内共享）
    // [1]     = RAM 1GB 块（PA 0x40000000，Normal，恒等映射保底）
    // [0x201] = 高 VA 1GB 块（同指 PA 0x40000000）：
    //           内核 VMA = 0xFFFFFF8000000000 + LMA，落在 VA 0xFFFFFF8040xxxxxx，
    //           L1 下标 = (VA>>30)&0x1FF = 0x201，块内偏移与 PA 一致，
    //           恰好 0xFFFFFF804008xxxx -> 0x4008xxxx
    ldr  x0, =boot_l1
    sub  x0, x0, x1
    ldr  x3, =0x00000705
    str  x3, [x0]
    ldr  x3, =0x40000701
    str  x3, [x0, #8]
    ldr  x3, =0x40000701
    str  x3, [x0, #0x1008]
    dsb  sy
    // ---- 3. 开 MMU：TTBR0 = TTBR1 = boot_l1 ----
    msr  ttbr0_el1, x0
    msr  ttbr1_el1, x0
    ldr  x1, =TCR_VAL
    msr  tcr_el1, x1
    ldr  x1, =MAIR_VAL
    msr  mair_el1, x1
    isb
    mrs  x3, sctlr_el1
    orr  x3, x3, #1          // SCTLR.M = 1
    msr  sctlr_el1, x3
    isb
    // ---- 4. 栈切到高 VA，跳进高地址内核（此后 PC 不再回低地址）----
    ldr  x28, =__stack_top
    mov  sp, x28
    ldr  x4, =kernel_main
    br   x4
.ltorg

.section .bss
.align 12
boot_l1:
    .space 0x1000            /* 早期一级表：TTBR0/TTBR1 共用 */

.section .text
.global uart_puts
.global uart_putc
.global uart_getc
.global uart_puthex8
.global read_cntfrq
.global read_cntpct
.global write_cntv_tval
.global write_cntv_ctl
.global read_cntv_ctl
.global irq_entry
.global mmu_enable
.global read_sctlr
.global hang
.global vectors

// ---- 寄存器常量 ----
.equ UART_BASE, 0x09000000
.equ DR,   0x0
.equ FR,   0x18
.equ TXFF, 5
.equ RXFE, 4

// 异常类别（ESR.EC，高 32 位中的 bit[31:26]）
.equ ESR_EC_SHIFT, 26
.equ ESR_EC_MASK,  0x3F

// ---- 异常处理路径：从向量表跳回来 ----
exc_taken:
    ldr  x0, =msg_exc
    bl   uart_puts
    lsr  w0, w26, #ESR_EC_SHIFT
    and  w0, w0, #ESR_EC_MASK
    bl   uart_puthex8
    ldr  x0, =msg_nl
    bl   uart_puts

    // v0.15：FIQ/SError 落这里（未实现处理），打印 EC 后停机；
    // 内核入口改由 .text.boot 开 MMU 后直接跳高 VA。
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

// ---- write_cntv_tval：x0 = 倒计数值（CNTV_TVAL_EL0）----
write_cntv_tval:
    msr  cntv_tval_el0, x0
    ret

// ---- write_cntv_ctl：x0 = 控制字（CNTV_CTL_EL0，bit0=enable）----
write_cntv_ctl:
    msr  cntv_ctl_el0, x0
    isb
    ret

// ---- read_cntv_ctl：返回 x0 = CNTV_CTL_EL0 ----
read_cntv_ctl:
    mrs  x0, cntv_ctl_el0
    ret

// ---- IRQ 完整上下文：保存 x0-x30 + ELR + SPSR（288 字节帧）----
.macro IRQ_SAVE
    sub  sp, sp, #288
    stp  x0, x1,  [sp, #0]
    stp  x2, x3,  [sp, #16]
    stp  x4, x5,  [sp, #32]
    stp  x6, x7,  [sp, #48]
    stp  x8, x9,  [sp, #64]
    stp  x10, x11, [sp, #80]
    stp  x12, x13, [sp, #96]
    stp  x14, x15, [sp, #112]
    stp  x16, x17, [sp, #128]
    stp  x18, x19, [sp, #144]
    stp  x20, x21, [sp, #160]
    stp  x22, x23, [sp, #176]
    stp  x24, x25, [sp, #192]
    stp  x26, x27, [sp, #208]
    stp  x28, x29, [sp, #224]
    str  x30,     [sp, #240]
    mrs  x22, elr_el1
    mrs  x23, spsr_el1
    stp  x22, x23, [sp, #256]
.endm

.macro IRQ_RESTORE
    ldp  x22, x23, [sp, #256]
    msr  elr_el1, x22
    msr  spsr_el1, x23
    ldp  x0, x1,  [sp, #0]
    ldp  x2, x3,  [sp, #16]
    ldp  x4, x5,  [sp, #32]
    ldp  x6, x7,  [sp, #48]
    ldp  x8, x9,  [sp, #64]
    ldp  x10, x11, [sp, #80]
    ldp  x12, x13, [sp, #96]
    ldp  x14, x15, [sp, #112]
    ldp  x16, x17, [sp, #128]
    ldp  x18, x19, [sp, #144]
    ldp  x20, x21, [sp, #160]
    ldp  x22, x23, [sp, #176]
    ldp  x24, x25, [sp, #192]
    ldp  x26, x27, [sp, #208]
    ldp  x28, x29, [sp, #224]
    ldr  x30,     [sp, #240]
    add  sp, sp, #288
    eret
.endm

// ---- 同步异常入口（v0.13/v0.14）：保存现场 → C 裁决 → eret ----
// sync_handler(esr, far, frame) 返回 x0：0=继续（ELR/SPSR 由 C 按需改），非 0=panic
sync_entry:
    IRQ_SAVE
    mrs  x0, esr_el1
    mrs  x1, far_el1
    mov  x2, sp               // 帧指针：C 可改帧内 ELR/SPSR/寄存器
    bl   sync_handler
    cbnz x0, sync_panic
    IRQ_RESTORE
sync_panic:
    ldr  x0, =msg_panic
    bl   uart_puts
    bl   hang

// ---- IRQ 入口：保存现场 → C 处理器（v0.19 起传帧指针供调度器切换）→ 恢复现场 → eret ----
irq_entry:
    IRQ_SAVE
    mov  x0, sp               // v0.19：帧指针，调度器据此保存/恢复现场
    bl   irq_handler
    IRQ_RESTORE

// ---- user_launch（v0.14）：x0=用户入口, x1=SP_EL0 → eret 降到 EL0t ----
.global user_launch
user_launch:
    mrs  x2, daif
    ubfx x2, x2, #6, #4       // 保留当前 DAIF 掩码
    lsl  x2, x2, #6           // M[3:0]=0000：EL0t，SP 用 SP_EL0
    msr  sp_el0, x1
    msr  elr_el1, x0
    msr  spsr_el1, x2
    eret

// ---- 用户代码（v0.14）：拷到独立页以 EL0 跑；x0=系统调用号, x1=参数 ----
// 注意：整块（含 user_msg）被原样拷贝，字符串必须用 adr 位置无关取址；
// 不能用 ldr =user_msg——字面量池留在内核 .text，拷贝页超出 ±1MB 重定址范围
.global user_code
.global user_code_end
user_code:
    mov  x0, #0               // SYS_print
    adr  x1, user_msg
    svc  #0
    mov  x0, #1               // SYS_exit
    mov  x1, #42
    svc  #1
    brk  #0                   // 不应回到这里
user_msg:
    .ascii "hello from EL0!\n"
    .byte 0
user_code_end:

.ltorg                     // v0.14：就地倾倒字面量池，避免落进向量表尾部填充区

// ---- 坏进程代码（v0.18）：故意摸进程表没映的 VA，验证 EL0 异常隔离 ----
// 同样位置无关（adr 取址），必须经 proc 私有地址空间跑——
// 内核恒等表把 0x30000000 落在设备 1GB 块里，摸不出中止
.global user_bad
.global user_bad_end
user_bad:
    mov  x0, #0
    adr  x1, bad_msg
    svc  #0
    mov  x2, #0x3000
    movk x2, #0x3000, lsl #16   // x2 = 0x30000000（进程表未映射）
    ldr  x3, [x2]               // EL0 数据中止 → 内核杀进程
    mov  x0, #0
    adr  x1, bad_msg2
    svc  #0                     // 不应到达
    mov  x0, #1
    mov  x1, #7
    svc  #1
bad_msg:
    .ascii "bad: about to touch unmapped\n"
    .byte 0
bad_msg2:
    .ascii "bad: SURVIVED (must not print)\n"
    .byte 0
user_bad_end:

.ltorg

// ---- 调度演示进程（v0.19/v0.20）：A/B 两个进程体，被 sched 命令各起一个 ----
// 开局 SYS_getpid 存 x19（跨抢占保存/恢复），每轮 SYS_write 报到一次，
// 再忙等约 1.5-2s（给 tick 留出抢占窗口）；跑满 6 轮后以 pid 为退出码 SYS_exit。
// 位置无关：adr 取址、不用字面量池。
.align 2                   // 前面是 user_bad 的字符串数据，标签必须拉回 4 字节对齐
.global user_a
.global user_a_end
user_a:
    mov  x0, #4               // SYS_getpid
    svc  #0
    mov  x19, x0              // x19 = pid
    mov  x22, #0              // 轮次计数
a_loop:
    mov  x0, #3               // SYS_write
    adr  x1, a_msg
    mov  x2, #2
    svc  #0
    mov  x0, #5               // SYS_yield: yield between turns
    svc  #0
    add  x22, x22, #1
    cmp  x22, #6
    b.ge a_done
    mov  x20, #0
    movz x21, #0x6500
    movk x21, #0x1DCD, lsl #16 // x21 = 500,000,000
a_wait:
    add  x20, x20, #1
    cmp  x20, x21
    b.lt a_wait
    b    a_loop
a_done:
    mov  x0, #1               // SYS_exit
    mov  x1, x19              // 退出码 = pid
    svc  #1
a_msg:
    .ascii "A\n"
user_a_end:

.align 2
.global user_b
.global user_b_end
user_b:
    mov  x0, #4
    svc  #0
    mov  x19, x0
    mov  x22, #0
b_loop:
    mov  x0, #3
    adr  x1, b_msg
    mov  x2, #2
    svc  #0
    mov  x0, #5               // SYS_yield: yield between turns
    svc  #0
    add  x22, x22, #1
    cmp  x22, #6
    b.ge b_done
    mov  x20, #0
    movz x21, #0x6500
    movk x21, #0x1DCD, lsl #16
b_wait:
    add  x20, x20, #1
    cmp  x20, x21
    b.lt b_wait
    b    b_loop
b_done:
    mov  x0, #1
    mov  x1, x19
    svc  #1
b_msg:
    .ascii "B\n"
user_b_end:

// ---- v0.22：第三个演示进程 C，与 A/B 同构：getpid 报到、6 轮打印+忙等、退出码=pid ----
.align 2
.global user_c
.global user_c_end
user_c:
    mov  x0, #4               // SYS_getpid
    svc  #0
    mov  x19, x0              // x19 = pid
    mov  x22, #0              // 轮次计数
c_loop:
    mov  x0, #3               // SYS_write
    adr  x1, c_msg
    mov  x2, #2
    svc  #0
    mov  x0, #5               // SYS_yield: yield between turns
    svc  #0
    add  x22, x22, #1
    cmp  x22, #6
    b.ge c_done
    mov  x20, #0
    movz x21, #0x6500
    movk x21, #0x1DCD, lsl #16 // x21 = 500,000,000
c_wait:
    add  x20, x20, #1
    cmp  x20, x21
    b.lt c_wait
    b    c_loop
c_done:
    mov  x0, #1               // SYS_exit
    mov  x1, x19              // 退出码 = pid
    svc  #1
c_msg:
    .ascii "C\n"
user_c_end:

.ltorg

// ---- 坏指针写测试（v0.20）：SYS_write 指向未映射 VA，验证 fixup 返回 EFAULT ----
// 预期：系统调用返回 -1，进程不死，接着正常报到并以 0 退出。
.align 2
.global user_bw
.global user_bw_end
user_bw:
    mov  x0, #3               // SYS_write
    movz x1, #0x0000
    movk x1, #0x3000, lsl #16 // 0x30000000：进程表未映射
    mov  x2, #4
    svc  #0                   // 应返回 -1（EFAULT）
    cmn  x0, #1               // x0 == -1 ?
    b.eq bw_ok
    mov  x0, #1
    mov  x1, #99              // 不该到这：EFAULT 没返回
    svc  #1
bw_ok:
    mov  x0, #3
    adr  x1, bw_msg
    mov  x2, #15
    svc  #0
    mov  x0, #1
    mov  x1, #0
    svc  #1
bw_msg:
    .ascii "badw: survived\n"
    .byte 0
user_bw_end:

// ---- v0.25：读入 demo（user_d）——SYS_READ 读一行 UART 输入并回显，
// 验证读侧系统调用全链路。位置无关：adr 取址、不用字面量池。
.align 2
.global user_d
.global user_d_end
user_d:
    mov  x0, #3               // SYS_write
    adr  x1, d_msg1
    mov  x2, #18
    svc  #0
    mov  x0, #6               // SYS_read
    movz x1, #0xF000
    movk x1, #0x101F, lsl #16 // 0x101FF000：栈页底部缓冲（避开 SVC 帧）
    mov  x2, #64
    svc  #0
    cmn  x0, #1               // x0 == -1（EFAULT）？
    b.eq d_done
    mov  x20, x0              // 读到的字节数
    mov  x0, #3
    adr  x1, d_msg2
    mov  x2, #8
    svc  #0
    mov  x0, #3
    movz x1, #0xF000
    movk x1, #0x101F, lsl #16 // 回显缓冲内容
    mov  x2, x20
    svc  #0
    mov  x0, #3
    adr  x1, d_msg3
    mov  x2, #2
    svc  #0
d_done:
    mov  x0, #1               // SYS_exit
    mov  x1, #0
    svc  #1
d_msg1:
    .ascii "D: say something\r\n"
d_msg2:
    .ascii "D: got: "
d_msg3:
    .ascii "\r\n"
user_d_end:

// ---- v0.26：fork demo（user_f）——父进程 F 先在栈底缓冲写魔法 0x1234，
// SYS_FORK 克隆后：父读回应为原值（拷贝独立），子写 0x55 读回为自己副本。
// 注意：报信用完 x2=9 后，fork 前必须重装缓冲 VA——svc 帧只保证恢复
// 调 svc 当时的现场，fork 返回后 x2 还是 9（len 残留），不是缓冲指针。
.align 2
.global user_f
.global user_f_end
user_f:
    movz x2, #0xF000
    movk x2, #0x101F, lsl #16 // x2 = 0x101FF000：栈底缓冲
    movz x1, #0x1234
    movk x1, #0, lsl #16
    str  x1, [x2]               // v0.26调试：第一条指令就写栈底缓冲
    mov  x0, #3
    adr  x1, f_msg_alive
    mov  x2, #9
    svc  #0                   // 先报到，证明 F 活着
    mov  x0, #7                 // SYS_fork
    movz x2, #0xF000            // 重装缓冲 VA：上条报信用 x2=9 传参，
    movk x2, #0x101F, lsl #16   // svc 帧只恢复 svc 当时的现场，fork 返回后 x2 仍是 9
    svc  #0
    cmp  x0, #0
    b.eq f_child
    ldr  x1, [x2]               // 父：读回缓冲
    movz x3, #0x1234
    movk x3, #0, lsl #16
    cmp  x1, x3
    b.eq f_parent_ok
    mov  x0, #3
    adr  x1, f_msg_pb
    mov  x2, #24
    svc  #0
    mov  x0, #1
    mov  x1, #9
    svc  #1
f_parent_ok:
    mov  x0, #3
    adr  x1, f_msg_pok
    mov  x2, #24
    svc  #0
    mov  x0, #1
    mov  x1, #3
    svc  #1
f_child:
    movz x1, #0x55
    str  x1, [x2]               // 子：写自己的缓冲副本
    ldr  x1, [x2]
    movz x3, #0x55
    cmp  x1, x3
    b.eq f_child_ok
    mov  x0, #3
    adr  x1, f_msg_cb
    mov  x2, #23
    svc  #0
    mov  x0, #1
    mov  x1, #8
    svc  #1
f_child_ok:
    mov  x0, #3
    adr  x1, f_msg_cok
    mov  x2, #23
    svc  #0
    mov  x0, #1
    mov  x1, #7
    svc  #1
f_msg_alive:
    .ascii "F: alive\r\n"
f_msg_pok:
    .ascii "F: parent: copy intact\r\n"
f_msg_pb:
    .ascii "F: parent: copy broken\r\n"
f_msg_cok:
    .ascii "F: child: own copy ok\r\n"
f_msg_cb:
    .ascii "F: child: copy broken\r\n"
user_f_end:

    .ltorg

// ---- v0.29：exec 镜像 demo（user_e）——被子进程 exec 换上来的新镜像：
// 报个到、退出码 5。全 PC 相对引用，连着被拷进新代码页到 PROC_CODE_VA
// 也能跑；被 exec 时从内核 VA 装载（克隆表映不到内核 VA，demo 走内核源）。
.align 2
.global user_e
.global user_e_end
user_e:
    movz x0, #3
    adr  x1, e_msg
    adr  x2, e_msg_end
    subs x2, x2, x1
    svc  #0                   // SYS_WRITE：E 串
    mov  x0, #1
    movz x1, #5
    svc  #0                   // SYS_EXIT：退出码 5
e_msg:
    .ascii "E: exec ok, new image alive\r\n"
e_msg_end:
user_e_end:

// ---- v0.30：fork+exec+wait demo（user_g）——父 F fork 出子（C 槽位 2），
// 子 exec 把自身镜像里的 user_h 当用户 VA 传给 SYS_EXEC（v0.30 用户 VA
// 装载：内核按父表逐页翻译 PA 直拷），换新镜像报 H 串、退出码 6，
// 父 wait 收信用报 W 串。
.align 2
.global user_g
.global user_g_end
user_g:
    mov  x0, #7
    svc  #0                   // SYS_FORK：子 x0=0 跑 g_child，父拿 pid=2
    cmp  x0, #0
    b.eq g_child
    mov  x0, #9               // SYS_WAIT
    movz x1, #2
    svc  #0
    cmp  x0, #6
    b.eq g_parent_ok
    mov  x0, #3
    adr  x1, g_msg_wfail
    adr  x2, g_msg_wfail_end
    subs x2, x2, x1
    svc  #0
    mov  x0, #1
    movz x1, #4
    svc  #1
g_parent_ok:
    mov  x0, #3
    adr  x1, g_msg_gok
    adr  x2, g_msg_gok_end
    subs x2, x2, x1
    svc  #0
    mov  x0, #1
    movz x1, #3
    svc  #1
g_child:
    mov  x0, #8               // SYS_EXEC
    adr  x1, user_h           // v0.30：x1=用户 VA（自身镜像里的 blob）
    adr  x2, user_h_end
    subs x2, x2, x1
    svc  #0                   // 成功不返回：已切进新镜像
    // 失败路径 x0=-1：报 E 串、退出码 6
    mov  x0, #3
    adr  x1, g_msg_efail
    adr  x2, g_msg_efail_end
    subs x2, x2, x1
    svc  #0
    mov  x0, #1
    movz x1, #6
    svc  #1
g_msg_wfail:
    .ascii "W: parent: wait fail\r\n"
g_msg_wfail_end:
g_msg_gok:
    .ascii "W: parent: child code 6 ok\r\n"
g_msg_gok_end:
g_msg_efail:
    .ascii "C: child: exec failed\r\n"
g_msg_efail_end:
user_g_end:

// ---- v0.30：exec 用户 VA 装载演示（user_h）——被子进程用自身镜像里的
// 用户 VA 传给 SYS_EXEC 换上来的新镜像：报 H 串、退出码 6。全 PC 相对
// 引用，被 exec 从用户 VA 装载（内核按父表逐页翻译 PA 直拷）后跑。
.align 2
.global user_h
.global user_h_end
user_h:
    movz x0, #3
    adr  x1, h_msg
    adr  x2, h_msg_end
    subs x2, x2, x1
    svc  #0                   // SYS_WRITE：H 串
    mov  x0, #1
    movz x1, #6
    svc  #1                   // SYS_EXIT：退出码 6
h_msg:
    .ascii "H: user-va blob loaded\r\n"
h_msg_end:
user_h_end:

    .ltorg

.ltorg

// ---- mmu_enable：x0=MAIR, x1=TCR, x2=TTBR0，装表后置 SCTLR.M 开 MMU ----
// 调用前页表必须已填好且恒等映射当前 PC 所在区域
.align 2                   // v0.14：前面是字符串数据，标签必须拉回 4 字节对齐
mmu_enable:
    msr  mair_el1, x0
    msr  tcr_el1, x1
    msr  ttbr0_el1, x2
    isb
    mrs  x3, sctlr_el1
    orr  x3, x3, #1          // SCTLR.M = 1
    msr  sctlr_el1, x3
    isb
    ret

// ---- read_sctlr：返回 x0 = SCTLR_EL1 ----
read_sctlr:
    mrs  x0, sctlr_el1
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
    .if \kind == 0      // sync（v0.13：恢复路径，C 裁决跳过或 panic）
    b    sync_entry
    .elseif \kind == 1  // irq：完整上下文保存/恢复，eret 返回
    b    irq_entry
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
msg_panic:   .ascii "\nSYNC PANIC: unrecoverable exception, halting\n"
             .byte 0
