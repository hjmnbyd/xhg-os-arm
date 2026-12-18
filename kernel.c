/* XHG OS ARM — v0.9：物理页分配器（free_list）+ DMA 独立划区
 * kernel_main：GIC + 定时器初始化 → 页表 → 开 MMU → 页分配器 → shell 主循环
 * IRQ 由 start.S 的 irq_entry 保存现场后调进 irq_handler
 *
 * 支持命令：help / ver / echo <text> / uptime / mmu / pmem /
 *           palloc [dma] / pfree <hex> [dma] / ptest / clear
 * 中断：虚拟定时器每 1 秒触发一次，每 5 秒打印 "tick Ns"
 * 页表：L1（4KB 粒度，1GB 块）恒等映射——
 *   块 0（0-1GB，UART/GIC）= Device-nGnRE；块 1（1-2GB，RAM）= Normal WB
 * 页分配器：4KB 页，侵入式 free_list（空闲页头 8 字节存 next 指针）；
 *   x86 线 DMA 教训落地——顶部 1MB 独立划为 DMA 池，独立链表，
 *   通用分配器永不触碰；收包引擎默认不上电（本版无网络驱动，仅划区预留）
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
    uart_puts("commands: help, ver, echo <text>, uptime, mmu, pmem,\r\n");
    uart_puts("          palloc [dma], pfree <hex> [dma], ptest, clear\r\n");
}

static void cmd_ver(void)
{
    uart_puts("XHG OS ARM64 v0.9-pmm (aarch64, QEMU virt)\n");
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

/* ---- v0.9：物理页分配器（free_list）+ DMA 独立划区 ---- */

#define PAGE_SHIFT  12
#define PAGE_SIZE   (1UL << PAGE_SHIFT)

/* QEMU virt 默认 -m 128M，RAM = 0x40000000-0x48000000 */
#define RAM_BASE    0x40000000UL
#define RAM_SIZE    (128UL << 20)
#define RAM_END     (RAM_BASE + RAM_SIZE)

/* x86 线 DMA 教训：DMA 缓冲独立划区，不与内核元数据同区早分配。
 * RAM 顶部 1MB 划为 DMA 池，独立 free_list，通用分配器永不触碰；
 * 收包引擎默认不上电（本版无网络驱动，仅划区预留）。 */
#define DMA_POOL_SIZE   (1UL << 20)
#define DMA_POOL_BASE   (RAM_END - DMA_POOL_SIZE)

/* link.ld：栈顶（栈在 .bss 之后 16KB），分配器从其页对齐处向上 */
extern char __stack_top;

/* 侵入式空闲链表：空闲页头 8 字节存 next 指针，无元数据开销 */
struct freelist {
    struct freelist *next;
};

static struct freelist *gen_head;   /* 通用池 */
static struct freelist *dma_head;   /* DMA 池 */
static unsigned long gen_total, gen_free_cnt;
static unsigned long dma_total, dma_free_cnt;

static void pool_init(unsigned long start, unsigned long end,
                      struct freelist **head,
                      unsigned long *total, unsigned long *free_cnt)
{
    *head = 0;
    *total = 0;
    *free_cnt = 0;
    for (unsigned long pa = start; pa + PAGE_SIZE <= end; pa += PAGE_SIZE) {
        struct freelist *f = (struct freelist *)pa;
        f->next = *head;
        *head = f;
        (*total)++;
    }
    *free_cnt = *total;
}

static void *page_alloc(struct freelist **head, unsigned long *free_cnt)
{
    struct freelist *f = *head;
    if (f == 0)
        return 0;                 /* 池空，返回 NULL，不越界 */
    *head = f->next;
    (*free_cnt)--;
    return f;
}

static int page_free(struct freelist **head, void *p, unsigned long *free_cnt,
                     unsigned long *total, unsigned long base, unsigned long end)
{
    unsigned long pa = (unsigned long)p;
    if (pa < base || pa >= end || (pa & (PAGE_SIZE - 1)) != 0)
        return -1;                /* 越区/不对齐，拒绝 */
    if (*free_cnt >= *total)
        return -2;                /* 双重归还保护：空闲数不可能超过总数 */
    struct freelist *f = (struct freelist *)pa;
    f->next = *head;
    *head = f;
    (*free_cnt)++;
    return 0;
}

static void pmm_init(void)
{
    unsigned long gen_start = ((unsigned long)&__stack_top + PAGE_SIZE - 1)
                              & ~(PAGE_SIZE - 1);
    pool_init(gen_start, DMA_POOL_BASE, &gen_head, &gen_total, &gen_free_cnt);
    pool_init(DMA_POOL_BASE, RAM_END, &dma_head, &dma_total, &dma_free_cnt);
}

/* 64 位十六进制打印（v0.9 shell 验证用） */
static void uart_puthex64(unsigned long v)
{
    static const char hexd[] = "0123456789ABCDEF";
    for (int i = 60; i >= 0; i -= 4)
        uart_putc(hexd[(v >> i) & 0xF]);
}

static void cmd_pmem(void)
{
    uart_puts("RAM     : 0x");
    uart_puthex64(RAM_BASE);
    uart_puts("-0x");
    uart_puthex64(RAM_END);
    uart_puts("\r\nDMA pool: 0x");
    uart_puthex64(DMA_POOL_BASE);
    uart_puts("-0x");
    uart_puthex64(RAM_END);
    uart_puts(" (separate, x86 DMA lesson)\r\n");
    uart_puts("general : ");
    uart_putdec(gen_free_cnt);
    uart_puts("/");
    uart_putdec(gen_total);
    uart_puts(" pages free\r\ndma     : ");
    uart_putdec(dma_free_cnt);
    uart_puts("/");
    uart_putdec(dma_total);
    uart_puts(" pages free\r\n");
}

static void cmd_palloc(int dma)
{
    void *p = dma ? page_alloc(&dma_head, &dma_free_cnt)
                  : page_alloc(&gen_head, &gen_free_cnt);
    if (p == 0) {
        uart_puts(dma ? "dma pool empty\r\n" : "general pool empty\r\n");
        return;
    }
    uart_puts(dma ? "dma page: 0x" : "page: 0x");
    uart_puthex64((unsigned long)p);
    uart_puts("\r\n");
}

/* 解析十六进制（容忍 0x 前缀），返回值与结束位置 */
static unsigned long parse_hex(const char *s, const char **end)
{
    unsigned long v = 0;
    s = skip_spaces(s);
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    for (;;) {
        char c = *s;
        if (c >= '0' && c <= '9')
            v = v * 16 + (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f')
            v = v * 16 + (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F')
            v = v * 16 + (unsigned long)(c - 'A' + 10);
        else
            break;
        s++;
    }
    *end = s;
    return v;
}

static void cmd_pfree(const char *args)
{
    const char *end;
    unsigned long pa = parse_hex(args, &end);
    if (end == skip_spaces(args))
        goto bad;
    end = skip_spaces(end);
    int dma = 0;
    if (end[0] == 'd' && end[1] == 'm' && end[2] == 'a'
        && (end[3] == '\0' || end[3] == ' ')) {
        dma = 1;
        end = skip_spaces(end + 3);
    }
    if (*end != '\0')
        goto bad;
    int rc = dma ? page_free(&dma_head, (void *)pa, &dma_free_cnt,
                             &dma_total, DMA_POOL_BASE, RAM_END)
                 : page_free(&gen_head, (void *)pa, &gen_free_cnt,
                             &gen_total,
                             ((unsigned long)&__stack_top + PAGE_SIZE - 1)
                                 & ~(PAGE_SIZE - 1),
                             DMA_POOL_BASE);
    if (rc == 0) {
        uart_puts("freed 0x");
        uart_puthex64(pa);
        uart_puts("\r\n");
    } else {
        uart_puts("pfree: bad address (not page-aligned or out of pool)\r\n");
    }
    return;
bad:
    uart_puts("usage: pfree <hex> [dma]\r\n");
}

/* 压力测试：通用池全部拿空→写金丝雀→全归还→再拿空→校验。
 * 金丝雀写在页内偏移 8（free_list 只占页头 8 字节，互不踩）。
 * 归还按分配逆序，保证第二轮分配顺序与第一轮一致，金丝雀可逐页比对。 */
#define PTEST_MAX 32768
static void *ptest_slots[PTEST_MAX];

static void cmd_ptest(void)
{
    unsigned long n = 0;
    void *p;
    int canary_ok = 1;

    while (n < PTEST_MAX &&
           (p = page_alloc(&gen_head, &gen_free_cnt)) != 0) {
        *(unsigned long *)((char *)p + 8) = 0xA5A5C3C3DEAD1234UL ^ n;
        ptest_slots[n++] = p;
    }
    unsigned long n1 = n;

    while (n > 0)
        page_free(&gen_head, ptest_slots[--n], &gen_free_cnt, &gen_total,
                  ((unsigned long)&__stack_top + PAGE_SIZE - 1)
                      & ~(PAGE_SIZE - 1),
                  DMA_POOL_BASE);

    while (n < PTEST_MAX &&
           (p = page_alloc(&gen_head, &gen_free_cnt)) != 0) {
        if (*(unsigned long *)((char *)p + 8) !=
            (0xA5A5C3C3DEAD1234UL ^ n))
            canary_ok = 0;
        ptest_slots[n++] = p;
    }
    unsigned long n2 = n;

    while (n > 0)
        page_free(&gen_head, ptest_slots[--n], &gen_free_cnt, &gen_total,
                  ((unsigned long)&__stack_top + PAGE_SIZE - 1)
                      & ~(PAGE_SIZE - 1),
                  DMA_POOL_BASE);

    uart_puts("ptest: pass1=");
    uart_putdec(n1);
    uart_puts(" pass2=");
    uart_putdec(n2);
    uart_puts(" canary=");
    uart_puts(canary_ok ? "OK" : "FAIL");
    uart_puts(" pool=");
    uart_putdec(gen_free_cnt);
    uart_puts("/");
    uart_putdec(gen_total);
    uart_puts("\r\n");

    /* DMA 池小样验证：4 页拿→写→还→再拿→校验 */
    void *d[4];
    for (int i = 0; i < 4; i++) {
        d[i] = page_alloc(&dma_head, &dma_free_cnt);
        if (d[i])
            *(unsigned long *)((char *)d[i] + 8) = 0xDADAFEEDUL ^ (unsigned long)i;
    }
    int dma_ok = 1;
    for (int i = 0; i < 4; i++)
        if (d[i] && *(unsigned long *)((char *)d[i] + 8) !=
                         (0xDADAFEEDUL ^ (unsigned long)i))
            dma_ok = 0;
    for (int i = 0; i < 4; i++)
        if (d[i])
            page_free(&dma_head, d[i], &dma_free_cnt, &dma_total,
                      DMA_POOL_BASE, RAM_END);
    uart_puts("ptest dma: canary=");
    uart_puts(dma_ok ? "OK" : "FAIL");
    uart_puts(" pool=");
    uart_putdec(dma_free_cnt);
    uart_puts("/");
    uart_putdec(dma_total);
    uart_puts("\r\n");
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
    if (line[0] == 'p' && line[1] == 'm' && line[2] == 'e' && line[3] == 'm'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_pmem();
        return;
    }
    if (line[0] == 'p' && line[1] == 't' && line[2] == 'e' && line[3] == 's' && line[4] == 't'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_ptest();
        return;
    }
    if (line[0] == 'p' && line[1] == 'a' && line[2] == 'l' && line[3] == 'l'
        && line[4] == 'o' && line[5] == 'c'
        && (line[6] == '\0' || line[6] == ' ')) {
        const char *args = skip_spaces(line + 6);
        cmd_palloc(args[0] == 'd' && args[1] == 'm' && args[2] == 'a'
                   && (args[3] == '\0' || args[3] == ' '));
        return;
    }
    if (line[0] == 'p' && line[1] == 'f' && line[2] == 'r' && line[3] == 'e' && line[4] == 'e'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_pfree(line + 5);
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

    /* v0.9：物理页分配器——通用池 + DMA 独立池（x86 线教训落地） */
    pmm_init();
    uart_puts("v0.9 shell online, type 'help' (timer IRQ on, MMU on, PMM on)\n");

    for (;;) {
        uart_puts("xhg> ");
        unsigned int len = readline();
        exec_line(buf);
        (void)len;
    }
}
