/* XHG OS ARM — v0.8：MMU 恒等映射
 * kernel_main：GIC + 定时器初始化 → 页表 → 开 MMU → shell 主循环
 * IRQ 由 start.S 的 irq_entry 保存现场后调进 irq_handler
 *
 * 支持命令：help / ver / echo <text> / uptime / mmu / clear
 * 中断：虚拟定时器每 1 秒触发一次，每 5 秒打印 "tick Ns"
 * 页表：L1（4KB 粒度，1GB 块）恒等映射——
 *   块 0（0-1GB，UART/GIC）= Device-nGnRE；块 1（1-2GB，RAM）= Normal WB
 */

#define BUF_LEN 128

extern void uart_puts(const char *s);
extern void uart_putc(unsigned int c);
extern unsigned int uart_getc(void);
extern unsigned long read_cntfrq(void);
extern unsigned long read_cntpct(void);
extern void write_cntv_tval(unsigned long v);
extern void write_cntv_ctl(unsigned long v);
extern unsigned long read_cntv_ctl(void);
extern void mmu_enable(unsigned long mair, unsigned long tcr, unsigned long ttbr0);
extern unsigned long read_sctlr(void);
extern void hang(void);

/* ---- GICv2（QEMU virt：GICD 0x08000000，GICC 0x08010000）---- */
#define GICD_CTLR    (*(volatile unsigned int *)0x08000000)
#define GICD_ISENABLER0 (*(volatile unsigned int *)0x08000100)
#define GICC_CTLR    (*(volatile unsigned int *)0x08010000)
#define GICC_PMR     (*(volatile unsigned int *)0x08010004)
#define GICC_IAR     (*(volatile unsigned int *)0x0801000Cu)
#define GICC_EOIR    (*(volatile unsigned int *)0x08010010u)

/* 虚拟定时器 PPI：INTID 27（PPI 直接占 INTID 16-31，QEMU virt 实测 IAR=27） */
#define IRQ_VTIMER   27

static unsigned long g_freq;
static volatile unsigned int g_ticks;
static void uart_putdec(unsigned long v);

static void gic_init(void)
{
    GICC_PMR = 0xFF;              /* 优先级全放行 */
    GICD_ISENABLER0 = (1u << 27); /* 使能 PPI 27（虚拟定时器），banked 寄存器 */
    GICC_CTLR = 1;                /* GIC CPU 接口使能 */
    GICD_CTLR = 1;                /* GIC 分发器使能 */
}

/* 由 start.S 的 irq_entry 调用，返回后 eret */
void irq_handler(void)
{
    unsigned int iar = GICC_IAR;
    unsigned int id = iar & 0x3FF;

    if (id == IRQ_VTIMER) {
        g_ticks++;
        write_cntv_tval(g_freq);          /* 重装 1 秒 */
        if (g_ticks % 5 == 0) {
            uart_puts("[tick ");
            uart_putdec(g_ticks);
            uart_puts("s]\r\n");
        }
    }
    GICC_EOIR = iar;                      /* 写 EOIR 结束中断 */
}

static char buf[BUF_LEN];   /* 故意放 .bss，顺带验证 v0.4 的清零逻辑 */

/* 逐字符读一行：回显、退格抹字、\r 结束并补 \n；返回行长度 */
static unsigned int readline(void)
{
    unsigned int len = 0;
    for (;;) {
        unsigned int c = uart_getc() & 0xFF;
        if (c == '\r' || c == '\n') {
            uart_puts("\r\n");
            buf[len] = '\0';
            return len;
        }
        if (c == 0x08 || c == 0x7F) {           /* 退格 */
            if (len > 0) {
                len--;
                uart_puts("\b \b");
            }
            continue;
        }
        if (len < BUF_LEN - 1) {                 /* 缓冲满则丢弃 */
            buf[len++] = (char)c;
            uart_putc(c);                        /* 回显 */
        }
    }
}

/* 跳过前导空格，返回剩余串 */
static const char *skip_spaces(const char *s)
{
    while (*s == ' ')
        s++;
    return s;
}

static void cmd_help(void)
{
    uart_puts("commands: help, ver, echo <text>, uptime, mmu, clear\n");
}

static void cmd_ver(void)
{
    uart_puts("XHG OS ARM64 v0.8-shell (aarch64, QEMU virt)\n");
}

static void cmd_echo(const char *args)
{
    uart_puts(args);
    uart_puts("\r\n");
}

static void cmd_clear(void)
{
    uart_puts("\x1b[2J\x1b[H");   /* ANSI：清屏 + 光标回原点 */
}

/* 无符号 64 位转十进制（aarch64 有硬件除法，无需 libgcc） */
static void uart_putdec(unsigned long v)
{
    char tmp[21];
    int i = 0;
    if (v == 0) {
        uart_putc('0');
        return;
    }
    while (v > 0) {
        tmp[i++] = '0' + (v % 10);
        v /= 10;
    }
    while (i > 0)
        uart_putc(tmp[--i]);
}

static void cmd_uptime(void)
{
    unsigned long freq = read_cntfrq();
    unsigned long ticks = read_cntpct();
    uart_puts("uptime: ");
    uart_putdec(ticks / freq);
    uart_puts("s (ticks ");
    uart_putdec(ticks);
    uart_puts(" @ ");
    uart_putdec(freq);
    uart_puts("Hz)\r\n");
}

/* ---- v0.8：MMU 恒等映射 ---- */

/* L1 页表：4KB 粒度，512 项 × 1GB 块，放 .bss（v0.4 清零逻辑覆盖） */
static unsigned long l1_table[512] __attribute__((aligned(4096)));

#define DESC_BLOCK   0x1UL          /* [1:0]=01 block */
#define DESC_AF      (1UL << 10)   /* Access flag 必须置 1 */
#define DESC_SH_ISH  (3UL << 8)    /* Inner shareable */
#define ATTR_NORMAL  0UL           /* MAIR idx0 = Normal WB */
#define ATTR_DEVICE  1UL           /* MAIR idx1 = Device-nGnRE */

static unsigned long make_block(unsigned long pa_base, unsigned long attr_idx)
{
    return pa_base | DESC_AF | DESC_SH_ISH | (attr_idx << 2) | DESC_BLOCK;
}

static void mmu_init(void)
{
    /* 恒等映射：块 0 = 设备区（UART/GIC），块 1 = RAM（0x40000000 起） */
    l1_table[0] = make_block(0x00000000UL, ATTR_DEVICE);
    l1_table[1] = make_block(0x40000000UL, ATTR_NORMAL);

    unsigned long mair = (0xFFUL << 0)    /* idx0: Normal, inner+outer WB */
                       | (0x04UL << 8);   /* idx1: Device-nGnRE */
    /* T0SZ=25（39 位 VA，L1 起表），TG0=4KB，WB 缓存属性，内共享，IPS=40 位 */
    unsigned long tcr = (25UL << 0) | (1UL << 8) | (1UL << 10) | (3UL << 12)
                      | (2UL << 32) | (1UL << 23) /* EPD1：TTBR1 不用，关走表 */;

    mmu_enable(mair, tcr, (unsigned long)l1_table);
}

static void cmd_mmu(void)
{
    unsigned long sctlr = read_sctlr();
    uart_puts("SCTLR.M (MMU) = ");
    uart_putdec(sctlr & 1);
    uart_puts(", SCTLR = 0x");
    uart_putdec(sctlr >> 16);   /* 只打高 48 位十进制太长，直接打全值 */
    uart_puts("\r\n");
    uart_puts("MMU on, identity-mapped: RAM normal, devices device-mem\r\n");
}

static void exec_line(const char *line)
{
    line = skip_spaces(line);
    if (*line == '\0')
        return;

    if (line[0] == 'h' && line[1] == 'e' && line[2] == 'l' && line[3] == 'p'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_help();
        return;
    }
    if (line[0] == 'v' && line[1] == 'e' && line[2] == 'r'
        && (line[3] == '\0' || line[3] == ' ')) {
        cmd_ver();
        return;
    }
    if (line[0] == 'c' && line[1] == 'l' && line[2] == 'e' && line[3] == 'a' && line[4] == 'r'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_clear();
        return;
    }
    if (line[0] == 'u' && line[1] == 'p' && line[2] == 't' && line[3] == 'i' && line[4] == 'm' && line[5] == 'e'
        && (line[6] == '\0' || line[6] == ' ')) {
        cmd_uptime();
        return;
    }
    if (line[0] == 'm' && line[1] == 'm' && line[2] == 'u'
        && (line[3] == '\0' || line[3] == ' ')) {
        cmd_mmu();
        return;
    }
    if (line[0] == 'e' && line[1] == 'c' && line[2] == 'h' && line[3] == 'o'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_echo(skip_spaces(line + 4));
        return;
    }
    uart_puts("unknown: ");
    uart_puts(line);
    uart_puts("  (try 'help')\r\n");
}

void kernel_main(void)
{
    uart_puts("C kernel_main entered!\n");

    /* v0.7：GIC + 虚拟定时器，每秒一次 IRQ */
    g_freq = read_cntfrq();
    gic_init();
    write_cntv_tval(g_freq);      /* 1 秒后第一响 */
    write_cntv_ctl(1);            /* 使能虚拟定时器 */
    __asm__ volatile("msr daifclr, #2" ::: "memory");  /* 开 IRQ */

    /* v0.8：恒等映射下开 MMU（内核继续跑在 0x40080000） */
    mmu_init();
    uart_puts("v0.8 shell online, type 'help' (timer IRQ on, MMU on)\n");

    for (;;) {
        uart_puts("xhg> ");
        unsigned int len = readline();
        exec_line(buf);
        (void)len;
    }
}
