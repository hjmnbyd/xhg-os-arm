/* XHG OS ARM — v0.13：同步异常恢复 + 只读页保护（内核堆/页表/内存命令沿用）
 * kernel_main：GIC + 定时器初始化 → 页表 → 开 MMU → 页分配器 → 内核堆 → shell 主循环
 * IRQ 由 start.S 的 irq_entry 保存现场后调进 irq_handler
 *
 * 支持命令：help / ver / echo <text> / uptime / mmu / pmem /
 *           palloc [dma] / pfree <hex> [dma] / ptest /
 *           kmalloc <bytes> / kfree <hex> / kheap / ktest / clear
 * 中断：虚拟定时器每 1 秒触发一次，每 5 秒打印 "tick Ns"
 * 页表：L1（4KB 粒度，1GB 块）恒等映射——
 *   块 0（0-1GB，UART/GIC）= Device-nGnRE；块 1（1-2GB，RAM）= Normal WB
 * 页分配器：4KB 页，侵入式 free_list（空闲页头 8 字节存 next 指针）；
 *   x86 线 DMA 教训落地——顶部 1MB 独立划为 DMA 池，独立链表，
 *   通用分配器永不触碰；收包引擎默认不上电（本版无网络驱动，仅划区预留）
 * 内核堆：v0.10 新增——从通用池划 2MB（512 页）作堆区，
 *   块分配器首次适应 + 头尾边界标记，释放时与物理相邻空闲块双向合并；
 *   魔数校验防越界 kfree / 双重归还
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
extern void user_launch(unsigned long entry, unsigned long sp);
extern char user_code[];
extern char user_code_end[];
extern char user_bad[];
extern char user_bad_end[];
extern char user_a[];                 /* v0.19：调度演示进程 A/B 代码块 */
extern char user_a_end[];
extern char user_b[];
extern char user_b_end[];
extern char user_c[];                 /* v0.22：调度演示进程 C */
extern char user_c_end[];
extern char user_bw[];                /* v0.20：坏指针写测试进程 */
extern char user_bw_end[];
extern char user_d[];                 /* v0.25：读入 demo 进程 */
extern char user_d_end[];
extern char user_f[];                 /* v0.26：fork demo 父进程 */
extern char user_f_end[];
extern char user_e[];                 /* v0.29：exec 镜像（被 loader 装入新进程） */
extern char user_e_end[];
extern char user_g[];                 /* v0.29：fork+exec+wait demo 父进程 */
extern char user_g_end[];
extern char user_h[];                 /* v0.30：exec 用户 VA 装载 demo 镜像 */
extern char user_h_end[];

/* link.ld：栈顶（栈在 .bss 之后 16KB），分配器从其页对齐处向上。
 * v0.15：内核链接在高 VA（TTBR1 范围），VMA - LMA = KERNEL_VA_BASE；
 * 引用内核自身符号的"物理地址"一律先减基准（与 link.ld/start.S 三处一致）。 */
#define KERNEL_VA_BASE  0xFFFFFF8000000000UL
extern char __stack_top;
extern char boot_l1[];        /* 早期一级表（start.S .bss），TTBR0/TTBR1 共用 */
#define STACK_TOP_PA \
    ((((unsigned long)&__stack_top - KERNEL_VA_BASE) + 0x1000UL - 1) \
        & ~(0x1000UL - 1))

/* v0.14：用户态系统调用号 */
#define SYS_PRINT  0UL
#define SYS_EXIT   1UL
#define SYS_PUTCHAR 2UL              /* v0.19：单字符输出（调度演示用） */
#define SYS_WRITE  3UL               /* v0.20：带用户指针校验的写串口 */
#define SYS_GETPID 4UL               /* v0.20：取进程号（调度槽位+1） */
#define SYS_YIELD  5UL               /* v0.23：协作式让出 CPU */
#define SYS_READ   6UL               /* v0.25：UART 读一行到用户缓冲 */
#define SYS_FORK 7UL               /* v0.26：克隆当前进程（页表+页内容拷贝） */
#define SYS_EXEC 8UL               /* v0.29：换镜像（x1=内核 blob VA，x2=长度） */
#define SYS_WAIT 9UL               /* v0.29：等子进程退出（x1=pid） */
#define PROC_STACK_VA  0x101FF000UL  /* v0.26：COW 裁决用（PROC_STACK_TOP-页，
                                       * 与下方 PROC_STACK_TOP 派生一致） */
static volatile unsigned long g_user_exit_target;
static volatile unsigned long g_user_exit_code;

/* v0.20：内核态中止修复点——copy_to/from_user 拷用户指针前挂上修复地址，
 * 越界触发内核态数据中止时 sync_handler 改 ELR 跳回去返回错误，
 * 不 panic 不杀进程（经典 fixup 手法）。 */
static volatile unsigned long g_abort_fixup;

/* 帧布局与 start.S 的 IRQ_SAVE 一致：x0-x30(0-240) + 空洞(248) + ELR(256) + SPSR(264)
 * （v0.19 从 sync_handler 一节上移到全局，调度器与异常处理共用） */
struct exc_frame {
    unsigned long x[31];      /* x0-x30，偏移 0-240 */
    unsigned long pad;        /* 248：IRQ_SAVE 帧的空洞，占位对齐 */
    unsigned long elr;        /* 256 */
    unsigned long spsr;       /* 264 */
};

/* ---- v0.19：进程调度器——两个用户进程共存，1 秒 tick 轮转 ----
 * 每进程保存完整异常帧（x0-x30/ELR/SPSR）+ SP_EL0；tick 打进 EL0 时
 * 存现场、切 TTBR0、换帧 eret 进另一进程。只认 EL0 现场（spsr.M=0）
 * 防止内核态收 tick 时误切换。 */
#define SCHED_NPROC 4
enum proc_state { PROC_IDLE = 0, PROC_READY, PROC_RUNNING, PROC_DONE, PROC_WAITING };
struct sched_proc {
    unsigned long ttbr0;          /* 进程 L1 表 PA */
    unsigned long sp_el0;         /* 用户 SP（异常帧不含，须单独存取） */
    int state;
    unsigned long exit_code;
    unsigned long ctx_switches;   /* v0.21：被切入用户态的次数 */
    unsigned long ticks_used;     /* v0.21：在跑时消耗的 tick 数 */
    unsigned long code_len;       /* v0.26：代码页字节数（fork 克隆用） */
    int priority;                 /* v0.27：0=最高，数字越大优先级越低 */
    unsigned long age;            /* v0.27：空转轮数（每空转 6 tick 临时提一级） */
    int wait_target;              /* v0.29：wait 等的是哪个槽位（-1=没在等） */
    void *pages[5];               /* code, stk, tl1, tl2, tl3 */
    struct exc_frame frame;
};
static struct sched_proc g_sched[SCHED_NPROC];
static int g_sched_cur = -1;      /* 正在跑的进程槽位，-1=内核态 */
static int g_sched_mode = 0;      /* sched 命令进行中 */
static volatile unsigned long g_sched_done_target;
static void sched_tick_switch(struct exc_frame *f);   /* v0.19：tick 抢占切换 */
static void sched_switch_to(struct sched_proc *np, struct exc_frame *f);
static void frame_copy(struct exc_frame *dst, const struct exc_frame *src);
static int clone_proc(struct sched_proc *np, struct exc_frame *ff);  /* v0.26：fork 克隆 */
static void proc_teardown(struct sched_proc *p);   /* v0.29：exec 换镜像要还旧页，先声明 */
static void tlb_flush(void);   /* v0.26：COW 裁决里要刷表，原型先声明 */
static int sched_pick_next(struct exc_frame *f);      /* v0.19：进程退出后接力 */
static int exec_proc(const char *blob, unsigned long blob_len, struct exc_frame *ff);  /* v0.29：exec 换镜像 */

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
static void uart_puthex64(unsigned long v);

static void gic_init(void)
{
    GICC_PMR = 0xFF;              /* 优先级全放行 */
    GICD_ISENABLER0 = (1u << 27); /* 使能 PPI 27（虚拟定时器），banked 寄存器 */
    GICC_CTLR = 1;                /* GIC CPU 接口使能 */
    GICD_CTLR = 1;                /* GIC 分发器使能 */
}

/* 由 start.S 的 irq_entry 调用（v0.19 起传入帧指针），返回后 eret */
void irq_handler(unsigned long frame_arg)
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
        /* v0.19：调度节拍——只在被打断的是用户进程（EL0 现场）时切换，
         * 内核态收 tick 一律照旧处理，避免切走内核现场。 */
        if (g_sched_mode && g_sched_cur >= 0
            && g_sched[g_sched_cur].state == PROC_RUNNING) {
            struct exc_frame *f = (struct exc_frame *)frame_arg;
            g_sched[g_sched_cur].ticks_used++;   /* v0.21：该 tick 归当前进程 */
            g_sched[g_sched_cur].age = 0;        /* v0.27：在跑不计数龄 */

            /* v0.27：所有 READY 进程空转计数龄，每 6 tick 有效优先级提一级 */
            for (int i = 1; i < SCHED_NPROC; i++) {
                struct sched_proc *p = &g_sched[i];
                if (p->state == PROC_READY)
                    p->age++;
            }
            if ((f->spsr & 0xFUL) == 0UL)
                sched_tick_switch(f);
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
    uart_puts("commands: help, ver, hva, echo <text>, uptime, mmu, l2, pmem,\r\n");
    uart_puts("          palloc [dma], pfree <hex> [dma], ptest,\r\n");
    uart_puts("          kmalloc <bytes>, kfree <hex>, kheap, ktest,\r\n");
    uart_puts("          stest, slab, proc, bad, badw, sched (prio A>B>C), ps, clear\r\n");
    uart_puts("          peek <hex>, poke <hex> <hex>, walk <hex va> [t0|t1|user],\r\n");
    uart_puts("          rotest, user, ud, fork, fw (fork+exec+wait), clear\r\n");
}

static void cmd_ver(void)
{
    uart_puts("XHG OS ARM64 v0.29-exec (aarch64, QEMU virt, kernel @ TTBR1 high VA)\n");
}

/* v0.15：高地址映射布局速览 */
static void cmd_hva(void)
{
    unsigned long ttbr0, ttbr1;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
    uart_puts("kernel  VMA 0x");
    uart_puthex64((unsigned long)cmd_hva);
    uart_puts(" -> PA 0x");
    uart_puthex64((unsigned long)cmd_hva - KERNEL_VA_BASE);
    uart_puts("\r\nTTBR0 (low VA, identity) = 0x");
    uart_puthex64(ttbr0 & 0xFFFFFFFFFFFFUL);
    uart_puts("\r\nTTBR1 (high VA, kernel)  = 0x");
    uart_puthex64(ttbr1 & 0xFFFFFFFFFFFFUL);
    uart_puts("\r\nboot_l1  VMA 0x");
    uart_puthex64((unsigned long)boot_l1);
    uart_puts(" PA 0x");
    uart_puthex64((unsigned long)boot_l1 - KERNEL_VA_BASE);
    uart_puts("\r\nstack top VMA 0x");
    uart_puthex64((unsigned long)&__stack_top);
    uart_puts(" PA 0x");
    uart_puthex64(STACK_TOP_PA);
    uart_puts("\r\nT0SZ=T1SZ=25: low VA 0-0x7FFFFFFFFF (user), high VA 0xFFFFFF8000000000+ (kernel)\r\n");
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

/* L1 页表：4KB 粒度，512 项。v0.11 起：
 *   项 0（0-1GB，UART/GIC）= 1GB 块（Device-nGnRE）
 *   项 1（1-2GB，RAM）    = 表描述符 → 512 张 L2 表（4KB 页全映射，v0.11）
 * L2 表从物理页池划 512 页（2MB，向下延展），RAM 内 4KB 页恒等映射，
 * RAM 外（0x48000000-0x80000000）留无效项，越界访问即触发翻译中止。 */
static unsigned long l1_table[512] __attribute__((aligned(4096)));

#define DESC_BLOCK   0x1UL          /* [1:0]=01 block */
#define DESC_TABLE   0x3UL          /* [1:0]=11 page / L1 表描述符用 01，见下 */
#define DESC_AF      (1UL << 10)   /* Access flag 必须置 1 */
#define DESC_SH_ISH  (3UL << 8)    /* Inner shareable */
#define ATTR_NORMAL  0UL           /* MAIR idx0 = Normal WB */
#define ATTR_DEVICE  1UL           /* MAIR idx1 = Device-nGnRE */

static unsigned long make_block(unsigned long pa_base, unsigned long attr_idx)
{
    return pa_base | DESC_AF | DESC_SH_ISH | (attr_idx << 2) | DESC_BLOCK;
}

/* v0.11：L2 页描述符（4KB 页，[1:0]=11） */
static unsigned long make_page(unsigned long pa, unsigned long attr_idx)
{
    return pa | DESC_AF | DESC_SH_ISH | (attr_idx << 2) | 0x3UL;
}

static unsigned long *l2_table;   /* L2 表（v0.11，构建在 PMM 之后） */

static void mmu_init(void)
{
    /* 恒等映射：块 0 = 设备区（UART/GIC）1GB 块；
     * 块 1 = RAM 区，v0.11 起改表描述符指向 L2 组（4KB 页粒度） */
    l1_table[0] = make_block(0x00000000UL, ATTR_DEVICE);
    /* 阶段 1 表描述符 [1:0]=11（01 是块描述符；阶段 2 表描述符才是 01） */
    l1_table[1] = ((unsigned long)l2_table & ~0xFFFUL) | 0x3UL;

    unsigned long mair = (0xFFUL << 0)    /* idx0: Normal, inner+outer WB */
                       | (0x04UL << 8);   /* idx1: Device-nGnRE */
    /* v0.15：双范围地址空间。T0SZ=T1SZ=25（各 39 位 VA），TG0/TG1=4KB，
     * EPD1=0 允许 TTBR1 走表（高 VA 内核映像靠 boot_l1 的 1GB 块映射，
     * TTBR1 由 start.S 早期引导装入，这里不动）。 */
    unsigned long tcr = (25UL << 0) | (1UL << 8) | (1UL << 10) | (3UL << 12)
                      | (25UL << 16) | (1UL << 24) | (1UL << 26) | (3UL << 28)
                      | (2UL << 32);

    /* v0.15：l1_table 在 .bss（高 VA），TTBR0 必须装物理地址 */
    mmu_enable(mair, tcr, (unsigned long)l1_table - KERNEL_VA_BASE);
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
    unsigned long gen_start = STACK_TOP_PA;
    pool_init(gen_start, DMA_POOL_BASE, &gen_head, &gen_total, &gen_free_cnt);
    pool_init(DMA_POOL_BASE, RAM_END, &dma_head, &dma_total, &dma_free_cnt);
}

/* ---- v0.11：二级页表（4KB 粒页）----
 * 4KB 页需要三级走表：L1(1GB 表项) → L2(512×2MB 表项) → L3(512×4KB 页)。
 * 表内存共 513 页（1 页 L2 + 512 页 L3，约 2MB）自通用池划取
 * （向下延展 + 连续性校验）。RAM 内 4KB 页恒等映射（Normal WB），
 * RAM 外 L2 项留无效。内核从此跑在页粒度映射上——shell/中断/压测
 * 全链路不变即为走表正确性的最强验证。 */

#define L3_GROUP_PAGES  512UL
#define L2_TOTAL_PAGES  (L3_GROUP_PAGES + 1UL)

static unsigned long *l2_table;   /* L2：512 项，每项管 2MB */
static unsigned long *l3_base;    /* L3 组：512 张表，每张 512 个 4KB 页项 */

static int l2_tables_build(void)
{
    unsigned long top = 0, prev = 0, got = 0;
    for (unsigned long i = 0; i < L2_TOTAL_PAGES; i++) {
        void *p = page_alloc(&gen_head, &gen_free_cnt);
        if (p == 0)
            return -1;
        unsigned long pa = (unsigned long)p;
        if (got > 0 && pa != prev - PAGE_SIZE)
            return -2;            /* 不连续，拒绝建表 */
        prev = pa;
        if (got == 0)
            top = pa;
        got += PAGE_SIZE;
    }
    l2_table = (unsigned long *)top;                    /* 最高页 = L2 */
    l3_base = (unsigned long *)(top + PAGE_SIZE - got); /* 其下 512 页 = L3 组 */

    for (unsigned long r = 0; r < 512; r++) {
        unsigned long region = 0x40000000UL + r * (512UL * PAGE_SIZE);
        if (region >= RAM_END) {
            l2_table[r] = 0;      /* RAM 外无效，越界访问即翻译中止 */
            continue;
        }
        l2_table[r] = ((unsigned long)(l3_base + r * 512) & ~0xFFFUL) | 0x3UL;
        unsigned long *t = l3_base + r * 512;
        for (unsigned long e = 0; e < 512; e++)
            t[e] = make_page(region + e * PAGE_SIZE, ATTR_NORMAL);
    }
    return 0;
}

static void cmd_l2(void)
{
    uart_puts("L1[1] (table desc) = 0x");
    uart_puthex64(l1_table[1]);
    uart_puts("\r\nL2 table           = 0x");
    uart_puthex64((unsigned long)l2_table);
    uart_puts("\r\nL3 group base      = 0x");
    uart_puthex64((unsigned long)l3_base);
    uart_puts("\r\n");
    /* 抽查三个代表 VA：内核、堆区、RAM 外 */
    static const unsigned long vas[3]
        = { 0x40080000UL, 0x47D00000UL, 0x48001000UL };
    static const char *names[3] = { "kernel", "kheap ", "beyond" };
    for (int i = 0; i < 3; i++) {
        unsigned long va = vas[i];
        unsigned long r = (va - 0x40000000UL) >> 21;
        unsigned long e = (va >> 12) & 0x1FF;
        unsigned long l2d = l2_table[r];
        uart_puts("  ");
        uart_puts(names[i]);
        uart_puts(" 0x");
        uart_puthex64(va);
        uart_puts(" L2[");
        uart_putdec(r);
        uart_puts("]=0x");
        uart_puthex64(l2d);
        if (!l2d) {
            uart_puts(" (invalid)\r\n");
            continue;
        }
        unsigned long l3d = *(unsigned long *)((l2d & ~0xFFFUL) + e * 8);
        uart_puts(" L3[e]=0x");
        uart_puthex64(l3d);
        if (l3d) {
            uart_puts(" PA=0x");
            uart_puthex64(l3d & ~0xFFFUL);
            uart_puts("\r\n");
        } else {
            uart_puts(" (invalid)\r\n");
        }
    }
    uart_puts("walk: TTBR0->L1->L2->L3(4KB page), kernel runs on it now\r\n");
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
                             STACK_TOP_PA,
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
                  STACK_TOP_PA,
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
                  STACK_TOP_PA,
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

/* ---- v0.10：内核堆（kmalloc/kfree）----
 * 堆区从通用物理页池划出（KHEAP_PAGES 页），块分配器管小于一页的分配。
 * 块布局：[头 16B：size|magic][payload size 字节][尾 8B：size]
 *   size = payload 容量（16 字节对齐）；magic 区分已用/空闲，防越界与双重归还；
 *   尾标记存块容量，kfree 时 O(1) 找到物理前一块做合并。
 * 分配：首次适应扫空闲链表；剩余 >= 最小块则切分。
 * 释放：置空闲 → 与物理后块合并 → 与物理前块合并（前块空闲才需查尾标记）。
 */

#define KHEAP_PAGES     512UL                       /* 2MB 堆区 */
#define KALIGN          16UL
#define KHDR_SIZE       16UL
#define KFOOT_SIZE      16UL   /* 16B 占位保证块步长 16 对齐（值在前 8B） */
#define KMIN_PAYLOAD    16UL
#define KMIN_BLOCK      (KHDR_SIZE + KMIN_PAYLOAD + KFOOT_SIZE)

#define MAGIC_USED      0x4B48454AD0UL   /* 'KHEA' 已用 */
#define MAGIC_FREE      0x4B48454AF0UL   /* 'KHEA' 空闲 */

struct khdr {
    unsigned long size;      /* payload 容量，16 对齐 */
    unsigned long magic;     /* MAGIC_USED / MAGIC_FREE */
};                           /* 严格 16 字节：头结构不放链表指针，
                              * 空闲链表 next 侵入 payload 首 8 字节（同 PMM 手法） */

/* 空闲链表 next 读写（存放在 payload 首 8 字节，仅空闲块有效） */
static struct khdr *fl_next(struct khdr *h)
{
    return *(struct khdr **)((char *)h + KHDR_SIZE);
}

static void fl_set_next(struct khdr *h, struct khdr *next)
{
    *(struct khdr **)((char *)h + KHDR_SIZE) = next;
}

static unsigned char *kheap_base;
static unsigned long kheap_size;
static struct khdr *kheap_free_head;    /* 空闲块链表（地址无序，首次适应） */
static unsigned long kheap_total, kheap_used, kheap_allocs, kheap_frees;

static void kheap_init(void)
{
    /* PMM 空闲链表头插，出页顺序 = 物理地址从高到低：
     * 首个拿到的页是通用池最高页，堆区必须向下延展。
     * 同时校验物理连续（开机早段必然连续，碎片化后防御性拒绝）。 */
    unsigned long top = 0, prev = 0, got = 0;
    kheap_base = 0;
    kheap_size = 0;
    kheap_free_head = 0;
    for (unsigned long i = 0; i < KHEAP_PAGES; i++) {
        void *p = page_alloc(&gen_head, &gen_free_cnt);
        if (p == 0)
            break;
        unsigned long pa = (unsigned long)p;
        if (got > 0 && pa != prev - PAGE_SIZE) {
            uart_puts("kheap: pool pages not contiguous, heap disabled\r\n");
            return;
        }
        prev = pa;
        if (got == 0)
            top = pa;
        got += PAGE_SIZE;
    }
    if (got < KMIN_BLOCK)
        return;
    kheap_base = (unsigned char *)(top + PAGE_SIZE - got);  /* 低端起点 */
    kheap_size = got;
    kheap_total = kheap_size;
    kheap_used = 0;
    kheap_allocs = 0;
    kheap_frees = 0;

    struct khdr *h = (struct khdr *)kheap_base;
    h->size = kheap_size - KHDR_SIZE - KFOOT_SIZE;
    h->magic = MAGIC_FREE;
    *(unsigned long *)((char *)h + KHDR_SIZE + h->size) = h->size;
    kheap_free_head = h;
}

/* 物理相邻的下一块头 */
static struct khdr *knext(struct khdr *h)
{
    unsigned long off = (unsigned long)h - (unsigned long)kheap_base
                        + KHDR_SIZE + h->size + KFOOT_SIZE;
    if (off >= kheap_size)
        return 0;
    return (struct khdr *)(kheap_base + off);
}

static void *kmalloc(unsigned long n)
{
    if (kheap_free_head == 0)
        return 0;
    unsigned long need = (n + KALIGN - 1) & ~(KALIGN - 1);
    if (need < KMIN_PAYLOAD)
        need = KMIN_PAYLOAD;

    struct khdr **prev = &kheap_free_head;
    for (struct khdr *h = kheap_free_head; h; h = fl_next(h)) {
        if (h->magic != MAGIC_FREE)
            return 0;             /* 链表损坏，拒绝分配（保守停机） */
        if (h->size >= need) {
            /* 切分：剩余够一个最小块才切 */
            if (h->size >= need + KMIN_BLOCK) {
                struct khdr *tail = (struct khdr *)((char *)h + KHDR_SIZE
                                                    + need + KFOOT_SIZE);
                tail->size = h->size - need - KHDR_SIZE - KFOOT_SIZE;
                tail->magic = MAGIC_FREE;
                *(unsigned long *)((char *)tail + KHDR_SIZE + tail->size)
                    = tail->size;
                fl_set_next(tail, fl_next(h));
                *prev = tail;
                h->size = need;
            } else {
                *prev = fl_next(h);
            }
            h->magic = MAGIC_USED;
            kheap_used += KHDR_SIZE + h->size + KFOOT_SIZE;
            kheap_allocs++;
            return (char *)h + KHDR_SIZE;
        }
        prev = (struct khdr **)((char *)h + KHDR_SIZE);
    }
    return 0;                     /* 没有放得下的空闲块 */
}

static int kfree(void *p)
{
    unsigned long pa = (unsigned long)p;
    if (pa < (unsigned long)kheap_base + KHDR_SIZE
        || pa >= (unsigned long)kheap_base + kheap_size
        || ((pa - KHDR_SIZE) & (KALIGN - 1)) != 0)
        return -1;                /* 不在堆内或不对齐 */
    struct khdr *h = (struct khdr *)(pa - KHDR_SIZE);
    if (h->magic != MAGIC_USED)
        return -2;                /* 双重归还 / 越界 kfree */

    h->magic = MAGIC_FREE;
    kheap_used -= KHDR_SIZE + h->size + KFOOT_SIZE;
    kheap_frees++;

    /* 与物理后块合并 */
    struct khdr *nx = knext(h);
    if (nx && nx->magic == MAGIC_FREE) {
        h->size += KHDR_SIZE + nx->size + KFOOT_SIZE;
        *(unsigned long *)((char *)h + KHDR_SIZE + h->size) = h->size;
        /* nx 从空闲链表摘除 */
        for (struct khdr **q = &kheap_free_head; *q;
             q = (struct khdr **)((char *)(*q) + KHDR_SIZE)) {
            if (*q == nx) {
                *q = fl_next(nx);
                break;
            }
        }
    }

    /* 与物理前块合并：前块尾标记正好贴在本块头前 */
    if ((unsigned long)h > (unsigned long)kheap_base) {
        unsigned long psize =
            *(unsigned long *)((char *)h - KFOOT_SIZE);
        struct khdr *pv = (struct khdr *)((char *)h - KFOOT_SIZE - psize
                                          - KHDR_SIZE);
        if ((unsigned long)pv >= (unsigned long)kheap_base
            && pv->magic == MAGIC_FREE
            && pv->size == psize
            && knext(pv) == h) {
            pv->size += KHDR_SIZE + h->size + KFOOT_SIZE;
            *(unsigned long *)((char *)pv + KHDR_SIZE + pv->size) = pv->size;
            h->magic = 0;         /* h 已并入 pv，抹掉头防误用 */
            return 0;             /* pv 本就在空闲链表，无需再插 */
        }
    }

    /* 独立空闲块：头插空闲链表 */
    fl_set_next(h, kheap_free_head);
    kheap_free_head = h;
    return 0;
}

static void cmd_kheap(void)
{
    uart_puts("heap  : 0x");
    uart_puthex64((unsigned long)kheap_base);
    uart_puts("-0x");
    uart_puthex64((unsigned long)kheap_base + kheap_size);
    uart_puts(" (");
    uart_putdec(kheap_size);
    uart_puts(" bytes, ");
    uart_putdec(KHEAP_PAGES);
    uart_puts(" pages from general pool)\r\n");
    uart_puts("used  : ");
    uart_putdec(kheap_used);
    uart_puts("  allocs=");
    uart_putdec(kheap_allocs);
    uart_puts(" frees=");
    uart_putdec(kheap_frees);
    uart_puts("\r\n");
    /* 空闲链表遍历统计 */
    unsigned long blocks = 0, free_bytes = 0, largest = 0;
    for (struct khdr *h = kheap_free_head; h; h = fl_next(h)) {
        blocks++;
        free_bytes += h->size;
        if (h->size > largest)
            largest = h->size;
    }
    uart_puts("free  : ");
    uart_putdec(free_bytes);
    uart_puts(" bytes in ");
    uart_putdec(blocks);
    uart_puts(" block(s), largest=");
    uart_putdec(largest);
    uart_puts("\r\n");
}

static void cmd_kmalloc(const char *args)
{
    const char *end;
    unsigned long n = parse_hex(args, &end);
    if (end == skip_spaces(args)) {
        uart_puts("usage: kmalloc <bytes> (hex or 0x hex)\r\n");
        return;
    }
    void *p = kmalloc(n);
    if (p == 0) {
        uart_puts("kmalloc: no fit block (n=");
        uart_putdec(n);
        uart_puts(")\r\n");
        return;
    }
    uart_puts("kmalloc(");
    uart_putdec(n);
    uart_puts(") = 0x");
    uart_puthex64((unsigned long)p);
    uart_puts("\r\n");
}

static void cmd_kfree(const char *args)
{
    const char *end;
    unsigned long pa = parse_hex(args, &end);
    if (end == skip_spaces(args)) {
        uart_puts("usage: kfree <hex>\r\n");
        return;
    }
    int rc = kfree((void *)pa);
    if (rc == 0) {
        uart_puts("kfree 0x");
        uart_puthex64(pa);
        uart_puts(" ok\r\n");
    } else if (rc == -2) {
        uart_puts("kfree: bad magic (double free or not a heap ptr)\r\n");
    } else {
        uart_puts("kfree: out of heap or misaligned\r\n");
    }
}

/* 压力测试：
 * pass1 尺寸组：7 种尺寸（8B～64KB）× 8 轮 = 56 个，头尾金丝雀，逆序归还；
 * pass2 耗尽组：64KB 拿到堆空（验证优雅 NULL），全归还；
 * 终检：空闲链表应回到 1 块 = 全堆（双向合并正确），金丝雀全对。 */
#define KTEST_SLOTS 256
static void *ktest_slots[KTEST_SLOTS];

static void cmd_ktest(void)
{
    static const unsigned long sizes[7]
        = { 8, 24, 100, 4096, 16384, 65536, 1 };
    int canary_ok = 1;

    /* pass1：7 种尺寸 × 8 轮，头尾金丝雀，逆序归还 */
    unsigned long n = 0;
    for (int round = 0; round < 8; round++) {
        for (int si = 0; si < 7 && n < KTEST_SLOTS; si++) {
            void *p = kmalloc(sizes[si]);
            if (p == 0) {
                uart_puts("ktest: unexpected NULL in pass1\r\n");
                goto done;
            }
            ktest_slots[n] = p;
            *(unsigned long *)p = 0xC0FFEE12UL ^ (unsigned long)n;
            *((unsigned char *)p + sizes[si] - 1)
                = (unsigned char)(0x5AU ^ n);
            n++;
        }
    }
    unsigned long n1 = n;
    while (n > 0) {
        n--;
        if (kfree(ktest_slots[n]) != 0)
            canary_ok = 0;
    }

    /* pass2：64KB 拿到堆空，验证优雅 NULL；再全归还 */
    unsigned long n2 = 0;
    while (n2 < KTEST_SLOTS) {
        void *p = kmalloc(65536);
        if (p == 0)
            break;
        ktest_slots[n2++] = p;
    }
    while (n2 > 0)
        if (kfree(ktest_slots[--n2]) != 0)
            canary_ok = 0;

    /* 终检：空闲块应合并回 1 块，容量 = 全堆 */
    unsigned long blocks = 0, free_bytes = 0;
    for (struct khdr *h = kheap_free_head; h; h = fl_next(h)) {
        blocks++;
        free_bytes += h->size;
    }
    unsigned long expect = kheap_size - KHDR_SIZE - KFOOT_SIZE;
    uart_puts("ktest: pass1=");
    uart_putdec(n1);
    uart_puts(" pass2=");
    uart_putdec(n2);
    uart_puts(" blocks=");
    uart_putdec(blocks);
    uart_puts(" free=");
    uart_putdec(free_bytes);
    uart_puts("/");
    uart_putdec(expect);
    uart_puts(" canary=");
    uart_puts(canary_ok && blocks == 1 && free_bytes == expect
              ? "OK" : "FAIL");
    uart_puts("\r\n");
done:
    return;
}

/* ---- v0.16：slab 对象池（定长对象快速路径）----
 * 每张 slab = 通用池 1 页（4KB），页头 struct slab，其后切定长对象；
 * 空闲对象首 8 字节存 next（侵入式单链，同 PMM/kheap 手法），
 * 归还时对象体毒化 0xA5，再分配时校验——空闲期间被写即报 use-after-free。
 * 两条链：partial（有空位）/ full（无空位）；slab 全空即刻还页给 PMM。
 * 对象 → slab 反查：slab 页来自 PMM 天然 4K 对齐，PA 恒等映射下页掩码即得。
 */
#define SLAB_POISON     0xA5

struct slab {
    struct slab *next;      /* cache 链表（partial/full） */
    void *freelist;         /* 本页空闲对象栈顶 */
    unsigned long free_cnt;
};                          /* 24 字节，对象区从 32 字节处开始（16 对齐） */

struct slab_cache {
    unsigned long obj_size;      /* 16 对齐后 */
    unsigned long objs_per_slab;
    struct slab *partial;
    struct slab *full;
    unsigned long slabs;         /* 当前持有页数 */
    unsigned long in_use;        /* 借出对象数 */
    unsigned long peak;          /* 借出峰值 */
    unsigned long uaf_hits;      /* 毒化校验命中次数 */
};

static void slab_cache_init(struct slab_cache *c, unsigned long obj_size)
{
    obj_size = (obj_size + KALIGN - 1) & ~(KALIGN - 1);
    if (obj_size < KMIN_PAYLOAD)
        obj_size = KMIN_PAYLOAD;
    c->obj_size = obj_size;
    c->objs_per_slab = (PAGE_SIZE - 32UL) / obj_size;
    c->partial = 0;
    c->full = 0;
    c->slabs = 0;
    c->in_use = 0;
    c->peak = 0;
    c->uaf_hits = 0;
}

static void slab_poison(void *obj, unsigned long obj_size)
{
    unsigned char *p = (unsigned char *)obj;
    for (unsigned long off = 8; off < obj_size; off++)
        p[off] = SLAB_POISON;
}

static int slab_grow(struct slab_cache *c)
{
    struct slab *s = page_alloc(&gen_head, &gen_free_cnt);
    if (s == 0)
        return -1;
    s->free_cnt = c->objs_per_slab;
    s->freelist = 0;
    unsigned char *obj = (unsigned char *)s + 32UL;
    /* 从高地址向低地址入栈：弹出顺序 = 低地址优先（确定性复用） */
    for (unsigned long i = c->objs_per_slab; i > 0; i--) {
        void *o = obj + (i - 1) * c->obj_size;
        slab_poison(o, c->obj_size);
        *(void **)o = s->freelist;
        s->freelist = o;
    }
    s->next = c->partial;
    c->partial = s;
    c->slabs++;
    return 0;
}

static void *slab_alloc(struct slab_cache *c)
{
    if (c->partial == 0 && slab_grow(c) != 0)
        return 0;
    struct slab *s = c->partial;
    void *o = s->freelist;
    s->freelist = *(void **)o;
    s->free_cnt--;

    /* 毒化校验：空闲期对象体（首 8 字节 next 除外）被写 = use-after-free */
    const unsigned char *p = (const unsigned char *)o;
    for (unsigned long off = 8; off < c->obj_size; off++) {
        if (p[off] != SLAB_POISON) {
            c->uaf_hits++;
            break;
        }
    }

    if (s->free_cnt == 0) {           /* partial → full */
        struct slab **pp = &c->partial;
        while (*pp != s)
            pp = &(*pp)->next;
        *pp = s->next;
        s->next = c->full;
        c->full = s;
    }
    c->in_use++;
    if (c->in_use > c->peak)
        c->peak = c->in_use;
    return o;
}

static int slab_free(struct slab_cache *c, void *obj)
{
    if (obj == 0 || ((unsigned long)obj & 15UL))
        return -1;
    struct slab *s = (struct slab *)((unsigned long)obj & ~(PAGE_SIZE - 1));
    /* 防错归还：slab 必须在本 cache 的 partial/full 链上 */
    struct slab **pp = &c->partial;
    int on_partial = 1;
    for (;;) {
        if (*pp == 0) {
            if (!on_partial) {
                return -1;            /* 不是本 cache 的对象 */
            }
            pp = &c->full;
            on_partial = 0;
            continue;
        }
        if (*pp == s)
            break;
        pp = &(*pp)->next;
    }
    /* 从链上摘下（若将变空/变 partial 再挂回） */
    *pp = s->next;

    slab_poison(obj, c->obj_size);
    *(void **)obj = s->freelist;
    s->freelist = obj;
    s->free_cnt++;
    c->in_use--;

    if (s->free_cnt == c->objs_per_slab) {   /* 全空 → 还页给 PMM */
        c->slabs--;
        page_free(&gen_head, (void *)s, &gen_free_cnt, &gen_total,
                  STACK_TOP_PA, DMA_POOL_BASE);
    } else if (on_partial) {
        s->next = c->partial;
        c->partial = s;
    } else {                                  /* full → partial */
        s->next = c->partial;
        c->partial = s;
    }
    return 0;
}

#define STEST_MAX       128
static struct slab_cache stest_cache;
static void *stest_slots[STEST_MAX];
static void *stest_slots2[STEST_MAX];

static void cmd_slab(void)
{
    uart_puts("slab: obj=");
    uart_putdec(stest_cache.obj_size);
    uart_puts(" per_slab=");
    uart_putdec(stest_cache.objs_per_slab);
    uart_puts(" slabs=");
    uart_putdec(stest_cache.slabs);
    uart_puts(" in_use=");
    uart_putdec(stest_cache.in_use);
    uart_puts(" peak=");
    uart_putdec(stest_cache.peak);
    uart_puts(" uaf_hits=");
    uart_putdec(stest_cache.uaf_hits);
    uart_puts("\r\n");
}

static void cmd_stest(void)
{
    slab_cache_init(&stest_cache, 120);
    uart_puts("stest: obj=120->");
    uart_putdec(stest_cache.obj_size);
    uart_puts(" per_slab=");
    uart_putdec(stest_cache.objs_per_slab);
    uart_puts("\r\n");

    unsigned long gen_before = gen_free_cnt;
    unsigned long n = stest_cache.objs_per_slab * 2 + 3;   /* 跨 3 张 slab */
    if (n > STEST_MAX) {
        uart_puts("stest: n exceeds slots\r\n");
        return;
    }
    int ok = 1;

    /* pass1：全拿空（3 张 slab），写图案，查统计 */
    for (unsigned long i = 0; i < n; i++) {
        void *o = slab_alloc(&stest_cache);
        if (o == 0) {
            uart_puts("stest: alloc failed\r\n");
            return;
        }
        stest_slots[i] = o;
        *(unsigned long *)o = 0x510B0B5UL ^ i;
        *((unsigned char *)o + stest_cache.obj_size - 1)
            = (unsigned char)(0x5AU ^ i);
    }
    if (stest_cache.slabs != 3 || stest_cache.in_use != n
        || stest_cache.peak != n || stest_cache.uaf_hits != 0) {
        uart_puts("stest: pass1 stats wrong\r\n");
        ok = 0;
    }

    /* pass2：同页 LIFO 复用——还了立刻拿，应拿回同一块 */
    void *a = stest_slots[0];
    if (slab_free(&stest_cache, a) != 0) {
        uart_puts("stest: free rejected valid object\r\n");
        ok = 0;
    }
    void *b = slab_alloc(&stest_cache);
    if (b != a) {
        uart_puts("stest: LIFO reuse broken\r\n");
        ok = 0;
    }
    stest_slots[0] = b;

    /* pass3：全归还 → 页全退回 PMM → 再拿一轮，地址必须都在原集合内 */
    for (unsigned long i = n; i > 0; i--)
        if (slab_free(&stest_cache, stest_slots[i - 1]) != 0)
            ok = 0;
    if (stest_cache.slabs != 0 || stest_cache.in_use != 0
        || gen_free_cnt != gen_before) {
        uart_puts("stest: pages not returned to PMM\r\n");
        ok = 0;
    }
    for (unsigned long i = 0; i < n; i++) {
        void *o = slab_alloc(&stest_cache);
        if (o == 0) {
            uart_puts("stest: realloc failed\r\n");
            return;
        }
        stest_slots2[i] = o;
        int found = 0;
        for (unsigned long j = 0; j < n; j++)
            if (stest_slots[j] == o) {
                stest_slots[j] = 0;       /* 防重复命中 */
                found = 1;
                break;
            }
        if (!found) {
            uart_puts("stest: foreign address in reuse set\r\n");
            ok = 0;
        }
        *(unsigned long *)o = 0x510B0B5UL ^ i;
    }
    for (unsigned long i = n; i > 0; i--)
        if (slab_free(&stest_cache, stest_slots2[i - 1]) != 0)
            ok = 0;

    /* pass4：use-after-free 探针——归还后写对象体，再分配应命中毒化校验。
     * 先借一个占位对象防 slab 全空被整页退还 PMM（重 grow 会重新毒化，
     * 探针就打不中了）；保持 slab 在 partial 链上才能复现悬垂写。 */
    void *guard = slab_alloc(&stest_cache);
    void *o = slab_alloc(&stest_cache);
    if (guard == 0 || o == 0 || slab_free(&stest_cache, o) != 0) {
        uart_puts("stest: uaf probe alloc/free failed\r\n");
        ok = 0;
    } else {
        *(unsigned long *)((char *)o + 16) = 0xDEADBEEFUL;   /* 模拟悬垂写 */
        void *p = slab_alloc(&stest_cache);
        if (p != o || stest_cache.uaf_hits != 1) {
            uart_puts("stest: uaf detector missed\r\n");
            ok = 0;
        }
        if (p != 0)
            slab_free(&stest_cache, p);
        slab_free(&stest_cache, guard);
    }

    /* 终检：账面清零、页全还 */
    if (stest_cache.slabs != 0 || stest_cache.in_use != 0
        || gen_free_cnt != gen_before) {
        uart_puts("stest: leak detected\r\n");
        ok = 0;
    }
    uart_puts("stest: n=");
    uart_putdec(n);
    uart_puts(" slabs=0 in_use=0 gen_restored=");
    uart_putdec(gen_free_cnt == gen_before);
    uart_puts(" uaf_hits=");
    uart_putdec(stest_cache.uaf_hits);
    uart_puts(ok ? "  ALL OK" : "  FAIL");
    uart_puts("\r\n");
}

/* ---- v0.12：shell 内存读写（peek/poke）----
 * peek <hex>：读 8 字节并回显（限已映射区间 0-0x48000000，越界拒绝防中止风暴）；
 * poke <hex> <hex>：写 8 字节（限 RAM 0x40000000-0x48000000 且 8 对齐，
 *   设备区拒绝写——防误伤 UART/GIC）。配合页表与分配器做定点验证。 */

static void cmd_peek(const char *args)
{
    const char *end;
    unsigned long addr = parse_hex(args, &end);
    if (end == skip_spaces(args)) {
        uart_puts("usage: peek <hex>\r\n");
        return;
    }
    if (addr >= 0x48000000UL || (addr & 7)) {
        uart_puts("peek: unmapped or misaligned (0-0x48000000 only)\r\n");
        return;
    }
    uart_puts("peek 0x");
    uart_puthex64(addr);
    uart_puts(" = 0x");
    uart_puthex64(*(unsigned long *)addr);
    uart_puts("\r\n");
}

static void cmd_poke(const char *args)
{
    const char *end;
    unsigned long addr = parse_hex(args, &end);
    end = skip_spaces(end);
    unsigned long val = parse_hex(end, &end);
    if (end == skip_spaces(args) || *end != '\0') {
        uart_puts("usage: poke <hex addr> <hex val>\r\n");
        return;
    }
    if (addr < RAM_BASE || addr >= RAM_END || (addr & 7)) {
        uart_puts("poke: RAM only (0x40000000-0x48000000, 8-aligned)\r\n");
        return;
    }
    *(unsigned long *)addr = val;
    uart_puts("poke 0x");
    uart_puthex64(addr);
    uart_puts(" <- 0x");
    uart_puthex64(val);
    uart_puts(" ok\r\n");
}

/* v0.24：页表遍历自省——walk <hex va>，按 VA 最高位选 TTBR0/TTBR1 表，
 * 打印 L1/L2/L3 描述符与翻译结果。表项物理地址经恒等映射直读。 */
/* v0.28：freestanding 环境无 string.h，walk 选表参数要用短比较 */
static int streq(const char *a, const char *b)
{
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

/* v0.28：walk 核心——按给定表基址走 L1/L2/L3 并打印描述符 */
static void walk_core(unsigned long va, unsigned long table_pa, const char *tab)
{
    uart_puts("walk va=0x");
    uart_puthex64(va);
    uart_puts("[");
    uart_puts(tab);
    uart_puts("] ");

    /* L1（起始级，索引 va[38:30]）：块=01，表=11，无效=00 */
    unsigned long i1 = (va >> 30) & 0x1FF;
    unsigned long d1 = ((unsigned long *)table_pa)[i1];
    uart_puts(" L1[");
    uart_putdec(i1);
    uart_puts("]=0x");
    uart_puthex64(d1);
    if ((d1 & 3UL) == 0UL) {
        uart_puts("  invalid\r\n");
        return;
    }
    if ((d1 & 3UL) == 1UL) {              /* 1GB 块 */
        uart_puts("  1GB block -> PA=0x");
        uart_puthex64(d1 & ~0x3FFFFFFFUL);
        uart_puts(" attrs=0x");
        uart_puthex64(d1 & 0xFFFUL);
        uart_puts("\r\n");
        return;
    }

    /* L2（索引 va[20:12] 上一级）：2MB 块或 L3 表 */
    unsigned long i2 = (va >> 21) & 0x1FF;
    unsigned long d2 = ((unsigned long *)(d1 & ~0xFFFUL))[i2];
    uart_puts(" L2[");
    uart_putdec(i2);
    uart_puts("]=0x");
    uart_puthex64(d2);
    if ((d2 & 3UL) == 0UL) {
        uart_puts("  invalid\r\n");
        return;
    }
    if ((d2 & 3UL) == 1UL) {              /* 2MB 块 */
        uart_puts("  2MB block -> PA=0x");
        uart_puthex64(d2 & ~0x1FFFFFUL);
        uart_puts(" attrs=0x");
        uart_puthex64(d2 & 0xFFFUL);
        uart_puts("\r\n");
        return;
    }

    /* L3（索引 va[11:0] 上一级）：4KB 页 */
    unsigned long i3 = (va >> 12) & 0x1FF;
    unsigned long d3 = ((unsigned long *)(d2 & ~0xFFFUL))[i3];
    uart_puts(" L3[");
    uart_putdec(i3);
    uart_puts("]=0x");
    uart_puthex64(d3);
    if ((d3 & 3UL) == 3UL) {
        uart_puts("  4KB page -> PA=0x");
        uart_puthex64(d3 & ~0xFFFUL);
        uart_puts(" attrs=0x");
        uart_puthex64(d3 & 0xFFFUL);
    } else {
        uart_puts("  invalid\r\n");
        return;
    }
    uart_puts("\r\n");
}

/* v0.28：walk shell 命令——auto 按 VA 最高位选表，t0/t1 强制，用户 走当前调度进程表 */
static void cmd_walk(const char *args)
{
    const char *end;
    unsigned long va = parse_hex(args, &end);
    if (end == skip_spaces(args)) {
        uart_puts("usage: walk <hex va> [auto|t0|t1|user]\r\n");
        return;
    }

    unsigned long ttbr0, ttbr1;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
    int high = (va >> 63) != 0;
    unsigned long table_pa = high ? (ttbr1 & ~0xFFFUL)
                                  : (ttbr0 & ~0xFFFUL);
    const char *tab = "auto";
    const char *a2 = skip_spaces(end);
    if (*a2 != '\0') {
        if (streq(a2, "t0")) { table_pa = ttbr0 & ~0xFFFUL; tab = "t0"; }
        else if (streq(a2, "t1")) { table_pa = ttbr1 & ~0xFFFUL; tab = "t1"; }
        else if (streq(a2, "user")) {
            if (!(g_sched_mode && g_sched_cur >= 0)) {
                uart_puts("walk user: no sched process\r\n");
                return;
            }
            table_pa = g_sched[g_sched_cur].ttbr0;
            tab = "user";
        } else {
            uart_puts("usage: walk <hex va> [auto|t0|t1|user]\r\n");
            return;
        }
    }
    walk_core(va, table_pa, tab);
}

/* ---- v0.13：同步异常恢复 + 只读页保护 ----
 * sync_handler 由 start.S 的 sync_entry 调用（完整现场已保存）：
 * 返回 0 = 跳过故障指令继续跑，非 0 = panic 停机。
 * 目前只接宽数据中止的权限错误（RO 页写入）；其余一律 panic。 */

unsigned long g_ro_faults;
unsigned long g_cow_faults;   /* v0.26：fork COW 写时复制拦护次数 */

/* ---- v0.20：copy_to/from_user——内核↔用户数据搬运的安全封装 ----
 * 拷贝前挂修复点，用户指针越界触发内核态数据中止时跳到 fault 落点，
 * 返回未拷贝字节数（0=全部成功），不 panic 不杀进程。 */

static unsigned long copy_from_user(unsigned char *kdst, unsigned long uva,
                                    unsigned long len)
{
    /* ret 预设失败值：正常拷完清 0，fixup 跳进来时保持 len——
     * 两条路汇合到同一出口，编译器不会把 fault 路径优化掉 */
    unsigned long ret = len;
    g_abort_fixup = (unsigned long)&&ufault;
    for (unsigned long i = 0; i < len; i++)
        kdst[i] = *(volatile unsigned char *)(uva + i);
    ret = 0;                  /* 全部成功 */
ufault:
    g_abort_fixup = 0;
    return ret;
}

__attribute__((unused))
static unsigned long copy_to_user(unsigned long uva, const unsigned char *ksrc,
                                  unsigned long len)
{
    unsigned long ret = len;
    g_abort_fixup = (unsigned long)&&ufault;
    for (unsigned long i = 0; i < len; i++)
        *(volatile unsigned char *)(uva + i) = ksrc[i];
    ret = 0;
ufault:
    g_abort_fixup = 0;
    return ret;
}

unsigned long sync_handler(unsigned long esr, unsigned long far,
                           unsigned long frame_arg)
{
    struct exc_frame *f = (struct exc_frame *)frame_arg;
    unsigned long ec = (esr >> 26) & 0x3FUL;
    unsigned long dfsc = esr & 0x3FUL;

    if (ec == 0x15) {
        /* SVC from AArch64：用户态系统调用（v0.14） */
        uart_puts("XSVC nr="); uart_puthex64(f->x[0]);
        uart_puts(" x1="); uart_puthex64(f->x[1]);
        uart_puts(" x2="); uart_puthex64(f->x[2]); uart_puts("\r\n");
        if (f->x[0] == SYS_PRINT) {
            /* v0.20：改走安全拷贝，用户指针越界返回错误不再裸读 */
            static char pbuf[128];
            unsigned long len = 0;
            while (len < sizeof pbuf - 1) {
                if (copy_from_user((unsigned char *)pbuf + len,
                                   f->x[1] + len, 1) != 0)
                    break;
                if (pbuf[len] == '\0')
                    break;
                len++;
            }
            pbuf[len] = '\0';
            if (len == 0 && copy_from_user((unsigned char *)pbuf, f->x[1],
                                           1) != 0) {
                f->x[0] = 0xFFFFFFFFUL;        /* 指针整个踩空 */
            } else {
                uart_puts("[user] ");
                uart_puts(pbuf);
                f->x[0] = 0;
            }
        } else if (f->x[0] == SYS_PUTCHAR) {
            /* v0.19：单字符输出，调度演示进程报到用 */
            uart_putc((unsigned int)f->x[1]);
            f->x[0] = 0;
        } else if (f->x[0] == SYS_WRITE) {
            /* v0.20：带用户指针校验的写串口 */
            static char wbuf[128];
            unsigned long len = f->x[2];
            if (len > sizeof wbuf)
                len = sizeof wbuf;
            if (copy_from_user((unsigned char *)wbuf, f->x[1], len) == 0) {
                for (unsigned long i = 0; i < len; i++)
                    uart_putc((unsigned int)wbuf[i]);
                f->x[0] = len;
            } else {
                f->x[0] = ~(unsigned long)0;   /* EFAULT：指针越界（64 位全 1） */
            }
        } else if (f->x[0] == SYS_GETPID) {
            /* v0.20：进程号 = 调度槽位+1；非调度单进程固定 1 */
            f->x[0] = (g_sched_mode && g_sched_cur >= 0)
                          ? (unsigned long)(g_sched_cur + 1) : 1UL;
        } else if (f->x[0] == SYS_YIELD) {
            /* v0.23：协作式让出——EL0 进程主动交出 CPU，切到下一个
             * READY 进程；无下一家则原样返回继续跑。ELR 不动，
             * eret 回到 svc 的下一条指令。 */
            f->x[0] = 0;
            if (g_sched_mode && g_sched_cur >= 0
                && (f->spsr & 0xFUL) == 0UL)
                sched_tick_switch(f);
        } else if (f->x[0] == SYS_READ) {
            /* v0.25：UART 读一行到用户缓冲。逐字轮询；\r/\n 作行尾
             *（转换后不存），其余字符 copy_to_user 回用户；缓冲满即停。
             * 返回存下字节数，用户缓冲越界返回 EFAULT（64 位全 1）。 */
            unsigned long ret = 0;
            if (f->x[2] > 0) {
                unsigned long got = 0;
                while (got < f->x[2]) {
                    unsigned int c = uart_getc() & 0xFF;
                    uart_putc(c);                  /* 回显 */
                    if (c == '\r' || c == '\n')
                        break;                     /* 行尾：不存 */
                    if (copy_to_user((unsigned long)f->x[1] + got,
                                     (const unsigned char *)&c, 1) != 0) {
                        ret = ~(unsigned long)0;   /* EFAULT */
                        goto rd_done;
                    }
                    got++;
                }
                ret = got;
            }
rd_done:
            f->x[0] = ret;
        } else if (f->x[0] == SYS_FORK) {
            /* v0.26：fork——克隆当前进程到空闲槽位。父进程拿子 pid 继续跑，
             * 子进程 x0=0 立即起跑（同一 ELR，自己的 SP_EL0/TTBR0）。
             * 非调度模式或内核态调用返回 EFAULT。 */
            int slot = -1;
            if (g_sched_mode && (f->spsr & 0xFUL) == 0UL) {
                for (int i = 0; i < SCHED_NPROC; i++)
                    if (g_sched[i].state == PROC_IDLE) {
                        slot = i;
                        break;
                    }
            }
            /* v0.26 修法：先清 0 再克隆——clone_proc 拷ff 装子帧，
             * 子帧的 fork 返回值必须是 0；父帧事后单独装 pid */
            f->x[0] = 0;                               /* 子进程：返回 0 */
            if (slot < 0 || clone_proc(&g_sched[slot], f) != 0) {
                f->x[0] = ~(unsigned long)0;
            } else {
                struct sched_proc *np = &g_sched[slot];
                int cur = g_sched_cur;
                frame_copy(&g_sched[cur].frame, f);
                g_sched[cur].frame.x[0] = (unsigned long)(slot + 1);  /* 父进程：子 pid */
                __asm__ volatile("mrs %0, sp_el0" : "=r"(g_sched[cur].sp_el0));
                g_sched[cur].state = PROC_READY;
                f->x[0] = 0;
                sched_switch_to(np, f);
            }
        }
        /* v0.29：exec——把当前进程镜像换成 blob（内核 VA 源，成功不返回） */
        else if (f->x[0] == SYS_EXEC) {
            /* v0.29：x1=0/x2=0 时用内核默认 demo blob（user_e）——子进程在
             * PROC_CODE_VA 跑，adr 拿不到内核 VA（位置无关取址只对自身镜像
             * 有效）；x1 非空时走用户 VA 装载，留作下轮。 */
            const char *blob = (const char *)f->x[1];
            unsigned long len = f->x[2];
            if (!blob && !len) {
                blob = user_e;
                len = (unsigned long)(user_e_end - user_e);
            }
            if (g_sched_mode && (f->spsr & 0xFUL) == 0UL
                && blob && len && len < PAGE_SIZE) {
                if (exec_proc(blob, len, f) != 0)
                    f->x[0] = ~(unsigned long)0;
            } else {
                f->x[0] = ~(unsigned long)0;
            }
        }
        /* v0.29：wait——等子进程退出报信用。子进程已退完当场收；
         * 没退完就把自己挂 WAITING 切走，退出收账时唤醒。 */
        else if (f->x[0] == SYS_WAIT) {
            if (g_sched_mode && (f->spsr & 0xFUL) == 0UL) {
                int wslot = (int)(f->x[1] & 0xFFUL) - 1;
                if (wslot < 1 || wslot >= SCHED_NPROC
                    || g_sched[wslot].state == PROC_IDLE) {
                    f->x[0] = ~(unsigned long)0;   /* EINVAL */
                } else if (g_sched[wslot].state == PROC_DONE) {
                    f->x[0] = g_sched[wslot].exit_code;   /* 收尸并还页 */
                    proc_teardown(&g_sched[wslot]);
                    g_sched[wslot].state = PROC_IDLE;
                } else {
                    struct sched_proc *me = &g_sched[g_sched_cur];
                    me->state = PROC_WAITING;
                    me->wait_target = wslot;
                    if (sched_pick_next(f))
                        return 0;              /* 已切走，退出收账时唤醒 */
                    me->state = PROC_READY;    /* 无处可切（防御）：自回 READY */
                    f->x[0] = ~(unsigned long)0;
                }
            } else {
                f->x[0] = ~(unsigned long)0;
            }
        } else if (f->x[0] == SYS_EXIT) {
            /* v0.19：调度模式下进程退出 → 标记 DONE，接力下一进程；
             * 两个都退完才回内核落点。 */
            if (g_sched_mode && (f->spsr & 0xFUL) == 0UL) {
                struct sched_proc *p = &g_sched[g_sched_cur];
                p->exit_code = f->x[1];
                p->state = PROC_DONE;
                uart_puts("\r\n[sched] proc ");
                uart_putc((unsigned int)('A' + g_sched_cur));
                uart_puts(" exited code=");
                uart_putdec(f->x[1]);
                uart_puts("\r\n");
                /* v0.29：唤醒在等这个槽位的父进程，报信用装进它的帧 */
                for (int i = 1; i < SCHED_NPROC; i++) {
                    struct sched_proc *pp = &g_sched[i];
                    if (pp->state == PROC_WAITING && pp->wait_target == g_sched_cur) {
                        pp->state = PROC_READY;
                        pp->frame.x[0] = p->exit_code;
                        pp->wait_target = -1;
                    }
                }
                if (sched_pick_next(f))
                    return 0;          /* 已切进下一进程 */
                f->elr = g_sched_done_target;
            } else {
                g_user_exit_code = f->x[1];
                f->elr = g_user_exit_target;   /* 直接回内核落点，不跳过 */
            }
            unsigned long daif;
            __asm__ volatile("mrs %0, daif" : "=r"(daif));
            f->spsr = 0x5UL | ((daif & 0xFUL) << 6);  /* EL1h + SPx */
        } else {
            f->x[0] = 0xFFFFFFFFUL;        /* 未知调用号 */
        }
        return 0;
    }

    /* v0.26：COW 裁决前置——子进程写克隆栈页（RO 拦护）产生 EL0 数据中止
     * （EC=0x24），而 EL0 隔离杀进程的判定在下方先match，必须先裁：
     * 只有子栈 VA 范围的权限类中止才走 COW，其余照旧杀。 */
    if (g_sched_mode && g_sched_cur >= 0
        && (ec == 0x24 || ec == 0x25) && (dfsc & 0x3C) == 0x0C
        && far >= PROC_STACK_VA && far < PROC_STACK_VA + 0x1000UL) {
        struct sched_proc *cp = &g_sched[g_sched_cur];
        /* 裁决全程切内核恒等表——palloc 元数据与子 tl3 都是 PA 指针，
         * 子表不映，留在子表必翻译中止（克隆同律） */
        unsigned long child_ttbr0, kern_ttbr0;
        __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(child_ttbr0));
        kern_ttbr0 = (unsigned long)l1_table - KERNEL_VA_BASE;
        __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0));
        tlb_flush();
        void *np_page = page_alloc(&gen_head, &gen_free_cnt);
        if (np_page) {
            unsigned long *old = (unsigned long *)cp->pages[1];
            unsigned long *nw = (unsigned long *)np_page;
            for (int i = 0; i < 512; i++) nw[i] = old[i];
            unsigned long *tl3 = (unsigned long *)cp->pages[4];
            tl3[(PROC_STACK_VA >> 12) & 0x1FF]
                = make_page((unsigned long)np_page, ATTR_NORMAL)
                  | (1UL << 6);   /* v0.26：改回 EL0 可写（bit7 实测拦写） */
            cp->pages[1] = np_page;
            g_cow_faults++;
            uart_puts("[cow] copy-on-write page cloned, retrying\r\n");
        }
        __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(child_ttbr0) : "memory");
        tlb_flush();
        if (np_page)
            return 0;   /* elr 不动，原指令重试 */
        /* 分配失败：落回隔离/RO 路径处理 */
    }

    /* v0.18：EL0 异常隔离——来自低 EL 的中止/对齐类异常不再 panic，
     * 杀掉肇事进程回内核，系统照常跑（内核自身异常仍走 panic）。 */
    if ((f->spsr & 0xFUL) == 0UL
        && (ec == 0x20 || ec == 0x21 || ec == 0x22 || ec == 0x24
            || ec == 0x25 || ec == 0x2C)) {
        uart_puts("\n[proc] killed: EC=0x");
        uart_puthex64(ec);
        uart_puts(" DFSC=0x");
        uart_puthex64(dfsc);
        uart_puts(" FAR=0x");
        uart_puthex64(far);
        uart_puts("\r\n");
        /* v0.19：调度模式下坏进程被杀 → 同退出路径接力/收摊 */
        if (g_sched_mode) {
            struct sched_proc *p = &g_sched[g_sched_cur];
            p->exit_code = 0x100UL + ec;
            p->state = PROC_DONE;
            uart_puts("[sched] proc ");
            uart_putc((unsigned int)('A' + g_sched_cur));
            uart_puts(" killed\r\n");
            if (sched_pick_next(f))
                return 0;
            f->elr = g_sched_done_target;
        } else {
            g_user_exit_code = 0x100UL + ec;   /* 非正常退出码：256+EC */
            f->elr = g_user_exit_target;
        }
        unsigned long daif;
        __asm__ volatile("mrs %0, daif" : "=r"(daif));
        f->spsr = 0x5UL | ((daif & 0xFUL) << 6);
        return 0;
    }

    /* v0.20：内核态中止修复——copy_to/from_user 拷用户指针越界时，
     * 改 ELR 跳回拷贝函数的 fault 落点返回错误，不 panic。 */
    if (g_abort_fixup
        && (ec == 0x20 || ec == 0x21 || ec == 0x22 || ec == 0x24
            || ec == 0x25 || ec == 0x2C)) {
        f->elr = g_abort_fixup;
        g_abort_fixup = 0;
        unsigned long daif;
        __asm__ volatile("mrs %0, daif" : "=r"(daif));
        f->spsr = 0x5UL | ((daif & 0xFUL) << 6);
        return 0;
    }

    uart_puts("\n[sync] EC=0x");
    uart_puthex64(ec);
    uart_puts(" DFSC=0x");
    uart_puthex64(dfsc);
    uart_puts(" FAR=0x");
    uart_puthex64(far);
    uart_puts("\r\n");

    if (ec == 0x25 && (dfsc & 0x3C) == 0x0C) {
        /* v0.26：COW——调度模式下子进程写只读页（fork 克隆出的子栈）：
         * 拦下后Alloc新页拷内容、改 EL0 可写、原地重试同一条指令
         * （elr 不动）；父表与父页全程不动。 */
        if (g_sched_mode && g_sched_cur >= 0
            && far >= PROC_STACK_VA && far < PROC_STACK_VA + 0x1000UL) {
            struct sched_proc *cp = &g_sched[g_sched_cur];
            /* v0.26 修法：裁决全程切内核恒等表——palloc 元数据与子 tl3
             * 都是 PA 指针，子表不映，留在子表必翻译中止（克隆同律） */
            unsigned long child_ttbr0, kern_ttbr0;
            __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(child_ttbr0));
            kern_ttbr0 = (unsigned long)l1_table - KERNEL_VA_BASE;
            __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0));
            tlb_flush();
            void *np_page = page_alloc(&gen_head, &gen_free_cnt);
            if (np_page) {
                unsigned long *old = (unsigned long *)cp->pages[1];
                unsigned long *nw = (unsigned long *)np_page;
                for (int i = 0; i < 512; i++) nw[i] = old[i];
                unsigned long *tl3 = (unsigned long *)cp->pages[4];
                tl3[(PROC_STACK_VA >> 12) & 0x1FF]
                    = make_page((unsigned long)np_page, ATTR_NORMAL)
                      | (1UL << 6);   /* v0.26：改回 EL0 可写（bit7 实测拦写） */
                cp->pages[1] = np_page;
                g_cow_faults++;
                uart_puts("[cow] copy-on-write page cloned, retrying\r\n");
            }
            __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(child_ttbr0) : "memory");
            tlb_flush();
            if (np_page)
                return 0;   /* elr 不动，原指令重试 */
        }
        /* 数据中止 + 权限错误：RO 页写入，接住并跳过 */
        g_ro_faults++;
        uart_puts("[sync] permission fault caught, skipping instruction\r\n");
        f->elr += 4;
        return 0;
    }
    uart_puts("[sync] unrecoverable, panicking\r\n");
    return 1;
}

static void tlb_flush(void)
{
    __asm__ volatile("dsb ish\ntlbi vmalle1\nisb" ::: "memory");
}

/* rotest：palloc 一页 → L3 项改 EL1 只读 → 写它（应被接住）→
 * 验证写入未生效 → 恢复可写 → 再写（应成功）→ 归还。 */
static void cmd_rotest(void)
{
    void *p = page_alloc(&gen_head, &gen_free_cnt);
    if (p == 0) {
        uart_puts("rotest: palloc failed\r\n");
        return;
    }
    unsigned long va = (unsigned long)p;
    unsigned long r = (va - 0x40000000UL) >> 21;
    unsigned long e = (va >> 12) & 0x1FF;
    unsigned long *desc = l3_base + r * 512 + e;

    uart_puts("rotest: page 0x");
    uart_puthex64(va);
    uart_puts(" desc 0x");
    uart_puthex64(*desc);
    uart_puts("\r\n");

    unsigned long before = *(unsigned long *)p;
    *desc |= (1UL << 7);          /* AP[2]=1：EL1 只读 */
    tlb_flush();

    *(unsigned long *)p = 0x1234; /* 应触发权限中止并被 sync_handler 接住 */

    unsigned long got = *(unsigned long *)p;
    uart_puts("rotest: write blocked, value still 0x");
    uart_puthex64(got);
    uart_puts("\r\n");

    *desc &= ~(1UL << 7);         /* 恢复可写 */
    tlb_flush();
    *(unsigned long *)p = 0x1234;
    unsigned long after = *(unsigned long *)p;

    uart_puts("rotest: after restore value 0x");
    uart_puthex64(after);
    uart_puts(" faults=");
    uart_putdec(g_ro_faults);
    if (got != 0x1234 && after == 0x1234 && g_ro_faults == 1
        && got == before)
        uart_puts("  ALL OK\r\n");
    else
        uart_puts("  CHECK FAIL\r\n");

    page_free(&gen_head, p, &gen_free_cnt, &gen_total,
              STACK_TOP_PA,
              DMA_POOL_BASE);
}

/* v0.14：EL0 用户态试验——拷贝用户代码到独立页，AP 放开 EL0，
 * eret 降级执行；SVC 进内核打印/退出，回内核后恢复页权限并归还。 */
static void cmd_user(void)
{
    void *code = page_alloc(&gen_head, &gen_free_cnt);
    void *stk = page_alloc(&gen_head, &gen_free_cnt);
    if (code == 0 || stk == 0) {
        uart_puts("user: palloc failed\r\n");
        return;
    }
    unsigned long cva = (unsigned long)code;
    unsigned long r = (cva - 0x40000000UL) >> 21;
    unsigned long e = (cva >> 12) & 0x1FF;
    unsigned long *desc = l3_base + r * 512 + e;

    unsigned long len = (unsigned long)(user_code_end - user_code);
    for (unsigned long i = 0; i < len; i++)
        ((unsigned char *)code)[i] = ((unsigned char *)user_code)[i];

    *desc |= (1UL << 6);          /* AP[2:1]=01：EL0 可读写 */
    tlb_flush();

    uart_puts("user: launch at 0x");
    uart_puthex64(cva);
    uart_puts(" (");
    uart_putdec(len);
    uart_puts(" bytes)\r\n");

    g_user_exit_target = (unsigned long)&&resume;
    user_launch(cva, (unsigned long)stk + PAGE_SIZE);
resume:
    uart_puts("user: exited code=");
    uart_putdec(g_user_exit_code);
    uart_puts(", back in kernel\r\n");

    *desc &= ~(1UL << 6);         /* 恢复 EL1 专属，再归还 */
    tlb_flush();
    page_free(&gen_head, code, &gen_free_cnt, &gen_total,
              STACK_TOP_PA,
              DMA_POOL_BASE);
    page_free(&gen_head, stk, &gen_free_cnt, &gen_total,
              STACK_TOP_PA,
              DMA_POOL_BASE);
}

/* ---- v0.17：进程雏形——私有地址空间 + TTBR0 切换 ----
 * 用户进程拿到自己的一套 L1/L2/L3（TTBR0 指过去），内核高 VA 走 TTBR1 不受影响；
 * 进程表只带三样：设备区 2MB 块（SVC 里内核要用 UART/GIC）、用户代码页、用户栈页，
 * 内核恒等 RAM 区一概不映——用户摸不到内核页池，越界即翻译中止。
 * 用户 VA 固定：代码 0x10000000，栈顶 0x10200000（L2[128] 一张 L3 全覆盖）。
 * 退出后切回内核恒等表，五页全还。 */

#define PROC_CODE_VA    0x10000000UL
#define PROC_STACK_TOP  0x10200000UL

/* v0.19：建进程——分配五页、拷贝代码、建页表，填入 p；失败自清理返回 -1 */
static int proc_build(const char *blob, unsigned long blob_len,
                      struct sched_proc *p)
{
    void *code = page_alloc(&gen_head, &gen_free_cnt);
    void *stk = page_alloc(&gen_head, &gen_free_cnt);
    void *tl1 = page_alloc(&gen_head, &gen_free_cnt);
    void *tl2 = page_alloc(&gen_head, &gen_free_cnt);
    void *tl3 = page_alloc(&gen_head, &gen_free_cnt);
    if (!code || !stk || !tl1 || !tl2 || !tl3) {
        void *pages[5] = { code, stk, tl1, tl2, tl3 };
        for (int i = 0; i < 5; i++)
            if (pages[i])
                page_free(&gen_head, pages[i], &gen_free_cnt, &gen_total,
                          STACK_TOP_PA, DMA_POOL_BASE);
        return -1;
    }

    for (unsigned long i = 0; i < blob_len; i++)
        ((unsigned char *)code)[i] = blob[i];

    /* 建进程页表（此刻还在内核恒等表上，直接按 PA 写） */
    unsigned long *p1 = (unsigned long *)tl1;
    unsigned long *p2 = (unsigned long *)tl2;
    unsigned long *p3 = (unsigned long *)tl3;
    for (int i = 0; i < 512; i++) {
        p1[i] = 0;
        p2[i] = 0;
        p3[i] = 0;
    }
    /* 设备区 0x08000000-0x09FFFFFF：16 张 2MB 块（GIC+UART，SVC 处理要用） */
    for (unsigned long i = 0; i < 16; i++)
        p2[(0x08000000UL >> 21) + i] = make_block(0x08000000UL + i * (2UL << 20),
                                                  ATTR_DEVICE);
    /* 用户区 L2[128] → L3：代码页 + 栈页 */
    p2[PROC_CODE_VA >> 21] = ((unsigned long)tl3 & ~0xFFFUL) | 0x3UL;
    p3[(PROC_CODE_VA >> 12) & 0x1FF]
        = make_page((unsigned long)code, ATTR_NORMAL) | (1UL << 6);
    /* v0.25 修法：栈页 AP[2:1]=00 全 RW——内核 SVC 现场/拷贝要以 EL1 读写，
     * 01 只放行 EL0 会内核写撞权限中止（copy_to_user 伪报 EFAULT） */
    p3[(PROC_STACK_VA >> 12) & 0x1FF]
        = make_page((unsigned long)stk, ATTR_NORMAL) | (1UL << 6);  /* v0.26：AP[2:1]=01 EL0 可读写，demo 写栈底缓冲 */
    p1[0] = ((unsigned long)tl2 & ~0xFFFUL) | 0x3UL;   /* L1[0]：低 VA 0-1GB */

    p->pages[0] = code;
    p->pages[1] = stk;
    p->pages[2] = tl1;
    p->pages[3] = tl2;
    p->pages[4] = tl3;
    p->ttbr0 = (unsigned long)tl1 & ~0xFFFUL;
    p->code_len = blob_len;
    return 0;
}

/* v0.19：拆进程——五页全还（v0.29：自行切内核恒等表，用户表下也可安全调用） */
static void proc_teardown(struct sched_proc *p)
{
    /* v0.29：收尸动池页——池页按 PA 存元数据，用户表下直接翻必翻译拦
     * （FAR=池页 PA，v0.28 同律）。先切内核恒等表还页，再切回调用者。 */
    unsigned long cur_ttbr0, kern_ttbr0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(cur_ttbr0));
    kern_ttbr0 = (unsigned long)l1_table - KERNEL_VA_BASE;
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

    for (int i = 0; i < 5; i++)
        if (p->pages[i]) {
            page_free(&gen_head, p->pages[i], &gen_free_cnt, &gen_total,
                      STACK_TOP_PA, DMA_POOL_BASE);
            p->pages[i] = 0;
        }

    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(cur_ttbr0) : "memory");
    tlb_flush();
}

static void proc_run(const char *blob, unsigned long blob_len)
{
    struct sched_proc p;
    p.state = PROC_IDLE;
    if (proc_build(blob, blob_len, &p) != 0) {
        uart_puts("proc: palloc failed\r\n");
        return;
    }

    unsigned long kern_ttbr0
        = (unsigned long)l1_table - KERNEL_VA_BASE;    /* 内核恒等表 PA */

    uart_puts("proc: ttbr0 -> 0x");
    uart_puthex64(p.ttbr0);
    uart_puts(", user code 0x");
    uart_puthex64(PROC_CODE_VA);
    uart_puts("\r\n");

    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(p.ttbr0) : "memory");
    tlb_flush();

    g_user_exit_target = (unsigned long)&&resume;
    user_launch(PROC_CODE_VA, PROC_STACK_TOP);
resume:
    /* 落回内核先切回恒等表再碰低 VA */
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

    uart_puts("proc: exited code=");
    uart_putdec(g_user_exit_code);
    uart_puts(", ttbr0 restored\r\n");

    proc_teardown(&p);
}

static void cmd_proc(void)
{
    proc_run(user_code, (unsigned long)(user_code_end - user_code));
}

static void cmd_bad(void)
{
    proc_run(user_bad, (unsigned long)(user_bad_end - user_bad));
}

/* v0.20：坏指针写测试——SYS_write 指向未映射 VA，fixup 返回 EFAULT，进程不死 */
static void cmd_badw(void)
{
    proc_run(user_bw, (unsigned long)(user_bw_end - user_bw));
}

/* v0.25：读入 demo——用户态进程 D 打招呼、SYS_READ 读一行 UART 输入、
 * SYS_WRITE 原样回显，验证读侧系统调用全链路。 */
static void cmd_ud(void)
{
    proc_run(user_d, (unsigned long)(user_d_end - user_d));
}

/* ---- v0.26：fork demo——只起父进程（F），它 SYS_FORK 克隆出子进程，
 * 父子各自改各自栈底缓冲副本，互不影响。 */
static void cmd_fork(void)
{
    struct sched_proc *pp = &g_sched[0];
    pp->state = PROC_IDLE;
    if (proc_build(user_f, (unsigned long)(user_f_end - user_f), pp) != 0) {
        uart_puts("fork: palloc failed\r\n");
        return;
    }
    /* v0.26 修法：proc_build 不初始化帧——清零并装首启帧（sched 先例），
     * 否则复用槽位带着上轮旧现场起跑 */
    {
        unsigned long *ff = (unsigned long *)&pp->frame;
        for (unsigned long k = 0; k < sizeof(struct exc_frame) / 8; k++)
            ff[k] = 0;
        pp->frame.elr = PROC_CODE_VA;
        pp->frame.spsr = 0;
        pp->sp_el0 = PROC_STACK_TOP;
        pp->ctx_switches = 0;
        pp->ticks_used = 0;
    }
    for (int i = 1; i < SCHED_NPROC; i++)
        g_sched[i].state = PROC_IDLE;

    unsigned long kern_ttbr0
        = (unsigned long)l1_table - KERNEL_VA_BASE;

    uart_puts("fork: F ready, 1s tick, child clones on fork\r\n");

    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(pp->ttbr0) : "memory");
    tlb_flush();
    g_sched_mode = 1;
    g_sched_cur = 0;
    pp->state = PROC_RUNNING;
    g_user_exit_target = (unsigned long)&&fork_resume;
    g_sched_done_target = (unsigned long)&&fork_done;
    user_launch(PROC_CODE_VA, PROC_STACK_TOP);

fork_resume:
    /* 落回内核先切回恒等表再碰低 VA */
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

fork_done:
    /* v0.26 修法：杀进程落点先切回内核恒等表——父表不映 PMM 页，
     * 直接收摊必翻译中止（v0.18 隔离杀在非调度态无此问题，调度态才有）。 */
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();
    uart_puts("fork: all procs done, ttbr0 restored\r\n");
    for (int i = 0; i < SCHED_NPROC; i++)
        proc_teardown(&g_sched[i]);
    g_sched_mode = 0;
    g_sched_cur = -1;
}

/* v0.29：fork+exec+wait demo——父 F fork 出子（C 槽位 2），子 exec 换上
 * user_e 新镜像（报 E 串、退出码 5），父 wait 收信用。验证完整
 * 进程管道语义：克隆→换镜像→父等子→收尸报账。 */
static void cmd_fw(void)
{
    struct sched_proc *pp = &g_sched[0];
    pp->state = PROC_IDLE;
    /* v0.30：建像 Span 必须覆盖 user_h——exec 子进程用自身镜像里的
     * user_h VA（adr 取值 0x100000E4，即偏移 0xE4）当装载源，user_h 紧跟
     * user_g_end（偏移 0xD1）之后落在 Span 内，proc_build 才能把它拷进
     * 代码页；否则翻译出的 PA 对的是页内零，新镜像 udfig #0 全零乱序。 */
    if (proc_build(user_g, (unsigned long)(user_h_end - user_g), pp) != 0) {
        uart_puts("fw: palloc failed\r\n");
        return;
    }
    /* v0.26 先例：复用槽位先清零装首启帧 */
    {
        unsigned long *ff = (unsigned long *)&pp->frame;
        for (unsigned long k = 0; k < sizeof(struct exc_frame) / 8; k++)
            ff[k] = 0;
        pp->frame.elr = PROC_CODE_VA;
        pp->frame.spsr = 0;
        pp->sp_el0 = PROC_STACK_TOP;
        pp->ctx_switches = 0;
        pp->ticks_used = 0;
        pp->wait_target = -1;
    }
    for (int i = 1; i < SCHED_NPROC; i++)
        g_sched[i].state = PROC_IDLE;

    unsigned long kern_ttbr0
        = (unsigned long)l1_table - KERNEL_VA_BASE;

    uart_puts("fw: F ready, fork+exec+wait pipeline\r\n");

    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(pp->ttbr0) : "memory");
    tlb_flush();
    g_sched_mode = 1;
    g_sched_cur = 0;
    pp->state = PROC_RUNNING;
    g_user_exit_target = (unsigned long)&&fw_resume;
    g_sched_done_target = (unsigned long)&&fw_done;
    user_launch(PROC_CODE_VA, PROC_STACK_TOP);

fw_resume:
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

fw_done:
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();
    uart_puts("fw: all procs done, ttbr0 restored\r\n");
    for (int i = 0; i < SCHED_NPROC; i++)
        proc_teardown(&g_sched[i]);
    g_sched_mode = 0;
    g_sched_cur = -1;
}

/* v0.26：fork——克隆当前进程到空闲槽位。同步上下文里当前 TTBR0 就是父
 * 进程表，直接按用户 VA 读代码页/栈页内容；子进程帧=父帧（x0 清 0 作
 * fork 返回值），SP_EL0 指向子栈顶，切入由 sched_switch_to 完成。 */
static int clone_proc(struct sched_proc *np, struct exc_frame *ff)
{
    /* v0.26 修法：克隆全程切内核恒等表——palloc 元数据与子 tl3 都是 PA
     * 指针，子表不映，留在父表必翻译中止（克隆同律）。分配必须放在
     * 切表之后：page_alloc 碰的池页链表头是按 PA 存的，父用户表下
     * L2[573] 为空，直接翻译中止（FAR=池页 PA）。 */
    unsigned long parent_ttbr0, kern_ttbr0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(parent_ttbr0));
    kern_ttbr0 = (unsigned long)l1_table - KERNEL_VA_BASE;
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

    void *code = page_alloc(&gen_head, &gen_free_cnt);
    void *stk = page_alloc(&gen_head, &gen_free_cnt);
    void *tl1 = page_alloc(&gen_head, &gen_free_cnt);
    void *tl2 = page_alloc(&gen_head, &gen_free_cnt);
    void *tl3 = page_alloc(&gen_head, &gen_free_cnt);
    if (!code || !stk || !tl1 || !tl2 || !tl3) {
        void *pages[5] = { code, stk, tl1, tl2, tl3 };
        for (int i = 0; i < 5; i++)
            if (pages[i])
                page_free(&gen_head, pages[i], &gen_free_cnt, &gen_total,
                          STACK_TOP_PA, DMA_POOL_BASE);
        return -1;
    }

    struct sched_proc *cp = &g_sched[g_sched_cur];
    unsigned long clen = cp->code_len;
    unsigned long pcode = (unsigned long)cp->pages[0];  /* v0.26：按 PA 拷，
                                                        * 不依赖用户 VA 走表 */
    unsigned long pstk = (unsigned long)cp->pages[1];

    frame_copy(&np->frame, ff);      /* v0.26：子帧=父帧（x0 已清 0 作
                                       * fork 返回值；ff 在内核栈上，恒等表下可寻） */

    for (unsigned long i = 0; i < clen; i++)
        ((unsigned char *)code)[i] = *(unsigned char *)(pcode + i);
    for (unsigned long i = 0; i < PAGE_SIZE; i++)
        ((unsigned char *)stk)[i] = *(unsigned char *)(pstk + i);

    unsigned long *p1 = (unsigned long *)tl1;
    unsigned long *p2 = (unsigned long *)tl2;
    unsigned long *p3 = (unsigned long *)tl3;
    for (int i = 0; i < 512; i++) {
        p1[i] = 0;
        p2[i] = 0;
        p3[i] = 0;
    }
    for (unsigned long i = 0; i < 16; i++)
        p2[(0x08000000UL >> 21) + i] = make_block(0x08000000UL + i * (2UL << 20),
                                                  ATTR_DEVICE);
    p2[PROC_CODE_VA >> 21] = ((unsigned long)tl3 & ~0xFFFUL) | 0x3UL;
    p3[(PROC_CODE_VA >> 12) & 0x1FF]
        = make_page((unsigned long)code, ATTR_NORMAL) | (1UL << 6);
    p3[(PROC_STACK_VA >> 12) & 0x1FF]
        = make_page((unsigned long)stk, ATTR_NORMAL) | (1UL << 6)
          | (1UL << 7);  /* v0.26：子栈 bit7 拦写——COW 子进程写时触发
                           * [cow] 拦护后 Alloc 新页改可写（EL1 全程可写） */
    p1[0] = ((unsigned long)tl2 & ~0xFFFUL) | 0x3UL;

    np->pages[0] = code;
    np->pages[1] = stk;
    np->pages[2] = tl1;
    np->pages[3] = tl2;
    np->pages[4] = tl3;
    np->ttbr0 = (unsigned long)tl1 & ~0xFFFUL;
    np->sp_el0 = PROC_STACK_TOP;   /* v0.26 修法：必须是 VA（克隆初版误放 PA，
                                    * 子进程 eret 后 SP 撞表翻译中止） */
    np->state = PROC_READY;
    np->ctx_switches = 0;
    np->ticks_used = 0;
    np->exit_code = 0;
    np->code_len = clen;
    np->wait_target = -1;                  /* v0.29：wait 目标槽位，先置 -1 */

    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(parent_ttbr0) : "memory");
    tlb_flush();
    return 0;
}

/* v0.29：freestanding 环境下自备 memcpy——GCC 会把字节循环优化成对它的
 * 引用，-ffreestanding 只拦内置函数识别，拦不住这种展开。 */
void *memcpy(void *dst, const void *src, unsigned long n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;
    for (unsigned long i = 0; i < n; i++)
        d[i] = s[i];
    return dst;
}

/* ---- v0.29：exec——把当前进程镜像换成新 blob ----
 * x1=源镜像 VA（v0.30 起：内核 VA 或父表可译的用户 VA 都收，内核 VA 走
 * 恒等直拷，用户 VA 按父表逐页翻译 PA 后直拷），x2=长度。
 * 与 clone_proc 同套路：内核恒等表下分配五页、拷镜像、建表，
 * 区别在栈页全新可写（无 COW 拦护）、PC 指向 PROC_CODE_VA、还掉旧五页。
 * 成功不返回（新镜像从 PROC_CODE_VA 起跑），失败返回 -1。 */
/* v0.30：按给定父表把用户 VA 翻译成 PA（本项目口径：表=11、块=01、页=11；
 * L2 块直接给 2M 基址，L3 页给 4K 基址）。翻译失败（无效描述符）返回 0。 */
static unsigned long user_va_to_pa(unsigned long ttbr0, unsigned long va)
{
    unsigned long *l1 = (unsigned long *)ttbr0;
    unsigned long d = l1[(va >> 30) & 0x1FFUL];
    if ((d & 3UL) != 3UL)                  /* 必须是表描述符 */
        return 0;
    unsigned long *l2 = (unsigned long *)(d & ~0xFFFUL);
    d = l2[(va >> 21) & 0x1FFUL];
    if ((d & 3UL) == 3UL) {                /* L2 仍是表 → 走 L3 */
        unsigned long *l3 = (unsigned long *)(d & ~0xFFFUL);
        d = l3[(va >> 12) & 0x1FFUL];
        if ((d & 3UL) != 3UL)              /* 页描述符 */
            return 0;
        return d & ~0xFFFUL;
    }
    if ((d & 3UL) != 1UL)                  /* 2M 块描述符 */
        return 0;
    return d & ~0x1FFFFFUL;
}

/* v0.31：清残留——exec 还池旧五页前，把旧用户表（父表口径）里指向旧
 * 五页的项清零，免旧页复用后旧映射还在映射错内容（handover 12-28 遗留）。
 * L1 表=11、块=01、页=11；代码/栈页走 p3（4K），块项按 2M 对齐比对。 */
static void exec_scrub_residue(unsigned long old_ttbr0, void *old[5])
{
    unsigned long *l1 = (unsigned long *)old_ttbr0;
    for (int i = 0; i < 512; i++) {
        unsigned long d = l1[i];
        if ((d & 3UL) != 3UL)                 /* 表描述符 */
            continue;
        unsigned long *p2 = (unsigned long *)(d & ~0xFFFUL);
        for (int j = 0; j < 512; j++) {
            unsigned long e = p2[j];
            if ((e & 3UL) == 3UL) {           /* L2 仍是表 → 走 L3 */
                unsigned long *p3 = (unsigned long *)(e & ~0xFFFUL);
                for (int k = 0; k < 512; k++) {
                    unsigned long pe = p3[k];
                    if ((pe & 3UL) == 1UL) {   /* 页描述符 */
                        unsigned long pa = pe & ~0xFFFUL;
                        for (int m = 0; m < 5; m++)
                            if (pa == (unsigned long)old[m])
                                p3[k] = 0;
                    }
                }
            } else if ((e & 3UL) == 1UL) {     /* 2M 块 */
                unsigned long pa = e & ~0x1FFFFFUL;
                for (int m = 0; m < 5; m++)
                    if (pa == (unsigned long)old[m])
                        p2[j] = 0;
            }
        }
    }
}

/* v0.30：失败路径统一恢复父表再退（v0.29 失败时留在内核恒等表，
 * 父进程用户代码 VA 必翻译拦）。 */
static int exec_fail_restore(unsigned long parent_ttbr0, void *pages[5])
{
    for (int i = 0; i < 5; i++)
        if (pages[i])
            page_free(&gen_head, pages[i], &gen_free_cnt, &gen_total,
                      STACK_TOP_PA, DMA_POOL_BASE);
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(parent_ttbr0) : "memory");
    tlb_flush();
    return -1;
}

static int exec_proc(const char *blob, unsigned long blob_len, struct exc_frame *ff)
{
    struct sched_proc *cp = &g_sched[g_sched_cur];
    unsigned long parent_ttbr0, kern_ttbr0;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(parent_ttbr0));
    kern_ttbr0 = (unsigned long)l1_table - KERNEL_VA_BASE;
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

    void *code = page_alloc(&gen_head, &gen_free_cnt);
    void *stk = page_alloc(&gen_head, &gen_free_cnt);
    void *tl1 = page_alloc(&gen_head, &gen_free_cnt);
    void *tl2 = page_alloc(&gen_head, &gen_free_cnt);
    void *tl3 = page_alloc(&gen_head, &gen_free_cnt);
    if (!code || !stk || !tl1 || !tl2 || !tl3)
        return exec_fail_restore(parent_ttbr0,
            (void *[5]){ code, stk, tl1, tl2, tl3 });

    /* v0.30：源可为用户 VA——内核恒等表下按父表逐页翻译 PA 再拷
     * （用户 VA 在内核表下不映射，直接按 VA 拷必翻译拦；blob 尾页
     * 跨页时逐段各自翻译）。blob 长度受处理器 len < PAGE_SIZE 约束，
     * 跨页兜底也在这里。 */
    unsigned char *dst = (unsigned char *)code;
    unsigned long off = 0, src_va = (unsigned long)blob;
    uart_puts("XE1 va="); uart_puthex64((unsigned long)blob);
    uart_puts(" len="); uart_puthex64(blob_len); uart_puts("\r\n");
    while (off < blob_len) {
        unsigned long pa = (src_va < 0x800000000000UL)
            ? user_va_to_pa(parent_ttbr0, src_va) : src_va;
        uart_puts("XE2 va="); uart_puthex64(src_va);
        uart_puts(" pa="); uart_puthex64(pa); uart_puts("\r\n");
        if (!pa)
            return exec_fail_restore(parent_ttbr0,
                (void *[5]){ code, stk, tl1, tl2, tl3 });
        unsigned long chunk = PAGE_SIZE - (src_va & 0xFFFUL);
        if (chunk > blob_len - off)
            chunk = blob_len - off;
        /* v0.30 修法：源 VA 页内偏移必须带上——pa 是页基址，
         * 缺偏移就把页开头（旧镜像头字节）当 blob 头拷（v0.30 首版
         * 就这么把 user_g 的 fork 头拷进了新镜像，新进程一跑就 svc 7
         * 乱序）。src_va 跨页推进后每轮重新取页内偏移。 */
        unsigned long po = src_va & 0xFFFUL;
        for (unsigned long j = 0; j < chunk; j++)
            dst[off + j] = *(unsigned char *)(pa + po + j);
        src_va += chunk;
        off += chunk;
    }
    if (blob_len < PAGE_SIZE)      /* 尾页清余，别把旧镜像垃圾带进新代码页 */
        for (unsigned long i = blob_len; i < PAGE_SIZE; i++)
            ((unsigned char *)code)[i] = 0;
    uart_puts("XE3 copied\r\n");

    unsigned long *p1 = (unsigned long *)tl1;
    unsigned long *p2 = (unsigned long *)tl2;
    unsigned long *p3 = (unsigned long *)tl3;
    for (int i = 0; i < 512; i++) {
        p1[i] = 0;
        p2[i] = 0;
        p3[i] = 0;
    }
    for (unsigned long i = 0; i < 16; i++)
        p2[(0x08000000UL >> 21) + i] = make_block(0x08000000UL + i * (2UL << 20),
                                                  ATTR_DEVICE);
    p2[PROC_CODE_VA >> 21] = ((unsigned long)tl3 & ~0xFFFUL) | 0x3UL;
    p3[(PROC_CODE_VA >> 12) & 0x1FF]
        = make_page((unsigned long)code, ATTR_NORMAL) | (1UL << 6);
    p3[(PROC_STACK_VA >> 12) & 0x1FF]
        = make_page((unsigned long)stk, ATTR_NORMAL) | (1UL << 6);  /* 全新栈，全 RW */
    p1[0] = ((unsigned long)tl2 & ~0xFFFUL) | 0x3UL;

    /* 先记旧页还池，再装新页——顺序别反 */
    void *old[5];
    for (int i = 0; i < 5; i++)
        old[i] = cp->pages[i];
    cp->pages[0] = code;
    cp->pages[1] = stk;
    cp->pages[2] = tl1;
    cp->pages[3] = tl2;
    cp->pages[4] = tl3;
    cp->ttbr0 = (unsigned long)tl1 & ~0xFFFUL;
    cp->sp_el0 = PROC_STACK_TOP;
    cp->code_len = blob_len;
    cp->wait_target = -1;
    /* v0.31：清残留——旧五页还池前，把旧用户表里指向旧五页的项清零
     * （旧页复用后旧映射还在会映射错内容，handover 12-28 遗留建议第一条）。 */
    exec_scrub_residue(parent_ttbr0, old);
    for (int i = 0; i < 5; i++)
        if (old[i])
            page_free(&gen_head, old[i], &gen_free_cnt, &gen_total,
                      STACK_TOP_PA, DMA_POOL_BASE);

    /* 装新现场：x0=0（成功不返回，以下是保险），PC=代码页，SP=新栈顶 */
    ff->x[0] = 0;
    ff->elr = PROC_CODE_VA;
    ff->spsr = 0;              /* EL0 SP x，与 fork 子进程帧一致 */
    uart_puts("XE4 table ok\r\n");
    cp->frame = *ff;           /* 子槽位现场同步换新 */

    uart_puts("XE5 old freed\r\n");
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(cp->ttbr0) : "memory");
    tlb_flush();
    uart_puts("XE6 switched\r\n");
    uart_puts("XE7 cur="); uart_puthex64((unsigned long)g_sched_cur);
    uart_puts(" elr="); uart_puthex64(ff->elr); uart_puts("\r\n");
    return 0;
}

/* ---- v0.19：调度器核心 ----
 * tick 打进 EL0：存当前进程现场（含 SP_EL0——异常帧不含它，必须单独存取），
 * 挑另一 READY 进程，换 TTBR0、装它的帧和 SP_EL0，eret 即落入对方用户态。
 * 对方已退场则当前进程继续占跑。 */
static void frame_copy(struct exc_frame *dst, const struct exc_frame *src)
{
    unsigned long *d = (unsigned long *)dst;
    const unsigned long *s = (const unsigned long *)src;
    for (unsigned long i = 0; i < sizeof(struct exc_frame) / 8; i++)
        d[i] = s[i];
}

static void sched_switch_to(struct sched_proc *np, struct exc_frame *f)
{
    g_sched_cur = (int)(np - g_sched);    /* v0.22：槽位下标，勿用 0/1 二分硬编码 */
    np->state = PROC_RUNNING;
    np->ctx_switches++;                   /* v0.21：切入计数 */
    frame_copy(f, &np->frame);            /* 装对方现场到当前异常帧 */
    __asm__ volatile("msr sp_el0, %0" :: "r"(np->sp_el0) : "memory");
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(np->ttbr0) : "memory");
    tlb_flush();
}

/* v0.22：从当前槽位的下一个开始环形找第一个 READY 进程，没有则返回空 */
/* v0.27：优先级选种——所有 READY 里有效优先级最高（数字最小）的胜出，
 * 同级按轮转顺序取第一个；有效优先级含老龄提级（age>=6 每提一级，
 * 封顶 0），防止低优先级进程饿死。 */
static struct sched_proc *sched_next_ready(void)
{
    struct sched_proc *best = (void *)0;
    int best_eff = 0x7FFFFFFF;
    for (int i = 1; i < SCHED_NPROC; i++) {
        struct sched_proc *np
            = &g_sched[(g_sched_cur + i) % SCHED_NPROC];
        if (np->state != PROC_READY)
            continue;
        int eff = np->priority - (int)(np->age / 6);
        if (eff < 0)
            eff = 0;
        if (eff < best_eff) {
            best_eff = eff;
            best = np;
        }
    }
    return best;
}

static void sched_tick_switch(struct exc_frame *f)
{
    struct sched_proc *cur = &g_sched[g_sched_cur];
    struct sched_proc *np = sched_next_ready();

    frame_copy(&cur->frame, f);           /* 存当前现场 */
    __asm__ volatile("mrs %0, sp_el0" : "=r"(cur->sp_el0));

    if (np) {
        cur->state = PROC_READY;
        sched_switch_to(np, f);           /* 有下一家才切 */
    } else {
        cur->state = PROC_RUNNING;        /* v0.22：幸存者继续占跑且保持 RUNNING，
                                             否则后续 tick 不再记账 */
    }
}

/* 进程退出/被杀后接力：有 READY 进程切过去返回 1，否则返回 0 收摊回内核 */
static int sched_pick_next(struct exc_frame *f)
{
    struct sched_proc *np = sched_next_ready();
    if (!np)
        return 0;
    sched_switch_to(np, f);
    return 1;
}

static void cmd_sched(void)
{
    struct sched_proc *pa = &g_sched[0];
    struct sched_proc *pb = &g_sched[1];
    struct sched_proc *pc = &g_sched[2];

    pa->state = pb->state = pc->state = PROC_IDLE;
    if (proc_build(user_a, (unsigned long)(user_a_end - user_a), pa) != 0) {
        uart_puts("sched: palloc failed\r\n");
        return;
    }
    if (proc_build(user_b, (unsigned long)(user_b_end - user_b), pb) != 0) {
        uart_puts("sched: palloc failed\r\n");
        proc_teardown(pa);
        return;
    }
    if (proc_build(user_c, (unsigned long)(user_c_end - user_c), pc) != 0) {
        uart_puts("sched: palloc failed\r\n");
        proc_teardown(pa);
        proc_teardown(pb);
        return;
    }

    /* 首启帧：各进程都从各自入口起跑（尚未跑过、无历史现场可装） */
    for (int i = 0; i < 3; i++) {          /* v0.26：SCHED_NPROC 已扩 4，只点 A/B/C */
        struct sched_proc *p = &g_sched[i];
        unsigned long *f = (unsigned long *)&p->frame;
        for (unsigned long k = 0; k < sizeof(struct exc_frame) / 8; k++)
            f[k] = 0;
        p->frame.elr = PROC_CODE_VA;      /* 各进程用户入口 */
        p->frame.spsr = 0;                /* EL0t，DAIF 全清：用户态开中断 */
        p->sp_el0 = PROC_STACK_TOP;
        p->state = PROC_READY;
        p->ctx_switches = 0;              /* v0.21：统计清零，A 首启单独计 1 */
        p->ticks_used = 0;
    }
    pa->ctx_switches = 1;                 /* v0.21：下面 user_launch 直接切入 A */
    pa->priority = 0;                     /* v0.27：A 高、B 中、C 低 */
    pb->priority = 1;
    pc->priority = 2;
    pa->age = pb->age = pc->age = 0;

    g_sched_mode = 1;
    g_sched_cur = -1;
    g_sched_done_target = (unsigned long)&&sched_done;
    uart_puts("sched: A/B/C ready, priority A>B>C, aging 6t, 1s tick\r\n");

    unsigned long kern_ttbr0
        = (unsigned long)l1_table - KERNEL_VA_BASE;
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(pa->ttbr0) : "memory");
    tlb_flush();
    g_sched_cur = 0;
    pa->state = PROC_RUNNING;
    user_launch(PROC_CODE_VA, PROC_STACK_TOP);

sched_done:
    /* 两进程都退场：先切回内核恒等表，再收摊 */
    __asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(kern_ttbr0) : "memory");
    tlb_flush();

    /* v0.28：自测——内核表生效后按 PA 直读 A 表走一遍用户入口 VA */
    uart_puts("walk selftest A[user_a]:\r\n");
    walk_core(PROC_CODE_VA, g_sched[0].ttbr0, "selftest");

    uart_puts("sched: all procs done, ttbr0 restored\r\n");
    proc_teardown(pa);
    proc_teardown(pb);
    proc_teardown(pc);
    g_sched_mode = 0;
    g_sched_cur = -1;
}

/* v0.21：进程自省——打印调度槽位统计（sched 结束后即上次运行的留存值） */
static void cmd_ps(void)
{
    static const char *const st_name[] = { "IDLE", "READY", "RUN", "DONE", "WAIT" };
    for (int i = 0; i < SCHED_NPROC; i++) {
        struct sched_proc *p = &g_sched[i];
        uart_puts("ps: pid=");
        uart_putdec((unsigned long)(i + 1));
        uart_puts(" state=");
        uart_puts(st_name[p->state]);
        uart_puts(" prio=");
        uart_putdec((unsigned long)p->priority);
        uart_puts(" ctx=");
        uart_putdec(p->ctx_switches);
        uart_puts(" ticks=");
        uart_putdec(p->ticks_used);
        uart_puts(" exit=");
        uart_putdec(p->exit_code);
        uart_puts("\r\n");
    }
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
    if (line[0] == 'h' && line[1] == 'v' && line[2] == 'a'
        && (line[3] == '\0' || line[3] == ' ')) {
        cmd_hva();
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
    if (line[0] == 'l' && line[1] == '2'
        && (line[2] == '\0' || line[2] == ' ')) {
        cmd_l2();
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
    if (line[0] == 'k' && line[1] == 'h' && line[2] == 'e' && line[3] == 'a' && line[4] == 'p'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_kheap();
        return;
    }
    if (line[0] == 'k' && line[1] == 't' && line[2] == 'e' && line[3] == 's' && line[4] == 't'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_ktest();
        return;
    }
    if (line[0] == 'k' && line[1] == 'm' && line[2] == 'a' && line[3] == 'l' && line[4] == 'l' && line[5] == 'o' && line[6] == 'c'
        && (line[7] == '\0' || line[7] == ' ')) {
        cmd_kmalloc(line + 7);
        return;
    }
    if (line[0] == 'k' && line[1] == 'f' && line[2] == 'r' && line[3] == 'e' && line[4] == 'e'
        && (line[5] == '\0' || line[5] == ' ')) {
        cmd_kfree(line + 5);
        return;
    }
    if (line[0] == 'u' && line[1] == 's' && line[2] == 'e' && line[3] == 'r'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_user();
        return;
    }
    if (line[0] == 'r' && line[1] == 'o' && line[2] == 't' && line[3] == 'e'
        && line[4] == 's' && line[5] == 't'
        && (line[6] == '\0' || line[6] == ' ')) {
        cmd_rotest();
        return;
    }
    if (line[0] == 'p' && line[1] == 'e' && line[2] == 'e' && line[3] == 'k'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_peek(line + 4);
        return;
    }
    if (line[0] == 'p' && line[1] == 'o' && line[2] == 'k' && line[3] == 'e'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_poke(line + 4);
        return;
    }
    if (line[0] == 's' && line[1] == 'l' && line[2] == 'a' && line[3] == 'b'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_slab();
        return;
    }
    if (line[0] == 's' && line[1] == 't' && line[2] == 'e' && line[3] == 's'
        && line[4] == 't' && (line[5] == '\0' || line[5] == ' ')) {
        cmd_stest();
        return;
    }
    if (line[0] == 'p' && line[1] == 'r' && line[2] == 'o' && line[3] == 'c'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_proc();
        return;
    }
    if (line[0] == 'b' && line[1] == 'a' && line[2] == 'd'
        && (line[3] == '\0' || line[3] == ' ')) {
        cmd_bad();
        return;
    }
    if (line[0] == 's' && line[1] == 'c' && line[2] == 'h' && line[3] == 'e'
        && line[4] == 'd' && (line[5] == '\0' || line[5] == ' ')) {
        cmd_sched();
        return;
    }
    if (line[0] == 'b' && line[1] == 'a' && line[2] == 'd' && line[3] == 'w'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_badw();
        return;
    }
    if (line[0] == 'u' && line[1] == 'd'
        && (line[2] == '\0' || line[2] == ' ')) {
        cmd_ud();
        return;
    }
    if (line[0] == 'f' && line[1] == 'o' && line[2] == 'r' && line[3] == 'k'
        && (line[4] == '\0' || line[4] == ' ')) {
        cmd_fork();
        return;
    }
    if (line[0] == 'f' && line[1] == 'w'
        && (line[2] == '\0' || line[2] == ' ')) {
        cmd_fw();
        return;
    }
    if (line[0] == 'p' && line[1] == 's' && line[2] == '\0') {
        cmd_ps();
        return;
    }
    if (line[0] == 'w' && line[1] == 'a' && line[2] == 'l' && line[3] == 'k'
        && line[4] == ' ') {
        cmd_walk(skip_spaces(line + 5));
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
    /* v0.15：VBAR 改由 C 侧装载（旧 _start 引导路径已并入 .text.boot 早期段）；
     * vectors 符号现在是高 VA，VBAR 走 TTBR1 翻译到同一物理页 */
    extern char vectors[];
    __asm__ volatile("msr vbar_el1, %0\nisb" :: "r"((unsigned long)vectors) : "memory");

    uart_puts("C kernel_main entered!\n");

    /* v0.7：GIC + 虚拟定时器，每秒一次 IRQ */
    g_freq = read_cntfrq();
    gic_init();
    write_cntv_tval(g_freq);      /* 1 秒后第一响 */
    write_cntv_ctl(1);            /* 使能虚拟定时器 */
    __asm__ volatile("msr daifclr, #2" ::: "memory");  /* 开 IRQ */

    /* v0.9：物理页分配器——通用池 + DMA 独立池（x86 线教训落地）。
     * v0.11 起先于 MMU：L2 表组要从页池划内存。 */
    pmm_init();

    /* v0.11：二级页表——先划 L2 表组（512 页），再把 RAM 块降为 4KB 页粒度 */
    if (l2_tables_build() != 0) {
        uart_puts("l2: table build failed, cannot continue\r\n");
        hang();
    }

    /* v0.8/v0.11：恒等映射下开 MMU（RAM 走 L2 4KB 页，内核跑在页粒度映射上） */
    mmu_init();

    /* v0.10：内核堆——从通用池划 2MB，kmalloc/kfree 就位 */
    kheap_init();
    uart_puts("v0.28-walk shell online, type 'help' (IRQ/MMU/L2/PMM/kheap/peek/sync/user/highva/slab/proc/isolation/sched/syscall/copyfixup/psstat/yield/walk on)\n");

    for (;;) {
        uart_puts("xhg> ");
        unsigned int len = readline();
        exec_line(buf);
        (void)len;
    }
}
